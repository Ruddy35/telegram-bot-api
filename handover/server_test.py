#!/usr/bin/env python3
"""Server-level live acceptance test of hot handovers: the patched Bot API server in a container of the test image
(handover/server-test.Dockerfile) with --tdlib-restart-hot-handover (without it for --expect=cold), checked through its
HTTP API, its log and its metrics only. TEST ONLY, test bots only. See the section "Server-level acceptance test" in handover/README.md.

  server_test.py run --env-file <file> [options]  a live run; the environment file of handover/run_tests.sh
  server_test.py analyze <run directory>          analyse the events and the server log of a run again
  server_test.py selftest                          the analysis and the helpers on synthetic data (offline)
  server_test.py dry [--out <dir>]                 whole runs against a local mock of the server, its statistics port
                                                   and the cloud Bot API (offline)
  server_test.py mock --http-port ... --stat-port ... --cloud-port ... --log <file>
                                                   the mock alone, for the offline test of run_tests.sh with a docker
                                                   stand-in; it reads the server's variables from its environment

The bot under test T is used only through the server's HTTP API: getUpdates, probes (getMe, getChat of the channel C
and of the owner U, sendChatAction), a message to C every 10 s and one in-flight request per handover (sendVideo by
HARNESS_INFLIGHT_URL, else sendDocument of a generated file). The poster bot P posts to C through the cloud Bot API and
observes T's posts in C. Restarts are requested through the statistics port with a token generated for the run, the
next one only after the old instance of the previous one was closed (its log line). Before the first restart a pre-run
check (k=0) asks the owner U for the manual actions of a prompt, which T must receive (--no-pre-check skips it). At the
end T is logged out of the local server (logOut), so that a run leaves no authorization of T behind.

Exit codes: 0 pass, 1 a criterion failed, 2 usage or setup error, 3 aborted for safety at the first AUTH_KEY_ or
Logging out line. The tokens of T and P, api_hash and the statistics token are read from the environment file or
generated; they are never passed on a command line, and every output and artifact is redacted and then checked for
them. Python 3 standard library only.
"""
import argparse
import collections
import concurrent.futures
import contextlib
import http.server
import io
import itertools
import json
import os
import queue
import random
import re
import secrets
import shutil
import signal
import socket
import socketserver
import statistics
import string
import subprocess
import sys
import tempfile
import threading
import time
import traceback
import urllib.error
import urllib.parse
import urllib.request

EXIT_PASS, EXIT_FAIL, EXIT_USAGE, EXIT_ABORT = 0, 1, 2, 3
DEFAULT_IMAGE = 'telegram-bot-api:hh-test'
CLOUD_API = 'https://api.telegram.org'
TOKEN_RE = re.compile(r'[0-9]{5,}:[A-Za-z0-9_-]{30,}')
TOKEN_FULL_RE = re.compile(r'^[0-9]{5,}:[A-Za-z0-9_-]{30,}$')
ALLOWED_UPDATES = ['message', 'callback_query', 'my_chat_member', 'chat_member', 'channel_post', 'edited_channel_post']
MIB = 1024 * 1024

# log lines of the server and of the TDLib patches (RESTARTS.md, "Log messages"; telegram-bot-api/Client.cpp and
# ClientManager.cpp of the server branch at 29e2b8f; td-patches/0003; handover/0006); the first group of every line with
# a bot is the bot's label
NUM = r'([-+0-9.eE]+|inf|nan)'
LOG_PATTERNS = [
    ('L0', re.compile(r'Start graceful restart of TDLib instance of bot (\S+) with uptime ' + NUM +
                      r' because of (.+)$')),
    # a restart decided to be a usual one; the server logged it before every restart with the option became a hot
    # handover, so a run must never have it
    ('L7', re.compile(r'Restart TDLib instance of bot (\S+) without hot handover: (.+)$')),
    # the key step skipped: the bot has session_count 0 or 1 and no temporary keys, or session_count is unknown
    ('L8', re.compile(r'Skip temporary key for the next TDLib instance of bot (\S+): session_count is (\S+)$')),
    ('L1', re.compile(r'Prepared temporary key for the next TDLib instance of bot (\S+) in ' + NUM + r' seconds$')),
    ('L2', re.compile(r'Failed to prepare temporary key for the next TDLib instance of bot (\S+) in ' + NUM +
                      r' seconds: (.*)$')),
    ('pause', re.compile(r'Start graceful restart of TDLib instance after (\d+) updates received in ' + NUM)),
    ('L3', re.compile(r'Hand over bot (\S+) to a new TDLib instance: cut in ' + NUM +
                      r' seconds, copied (\d+) bytes of the database')),
    ('L4', re.compile(r'Handed over bot (\S+) to a new TDLib instance for restart in ' + NUM +
                      r' seconds; have (\d+) delayed queries')),
    # requests went to the old instance after the switch until the new one was connected or the timeout of 5 s
    # (RESTART_SUCCESSOR_CONNECT_TIMEOUT, telegram-bot-api/ClientManager.cpp:584 of the server branch at f461a74)
    ('route', re.compile(r'Route requests of bot (\S+) to the new TDLib instance ' + NUM +
                         r' seconds after the switch: (\S+)$')),
    ('cold', re.compile(r'Closed TDLib instance of bot (\S+) for restart in ' + NUM + r' seconds; have (\d+) delayed')),
    # the counts of the dropped updates by type in parentheses since the release, in which the old instance handles
    # messages of private chats and basic groups
    ('L5', re.compile(r'Close retired TDLib instance of bot (\S+) after ' + NUM +
                      r' seconds(, because of the lifetime limit)?: (\d+) updates dropped(?: \(([^)]*)\))?, (\d+) '
                      r'forwarded, (\d+) duplicates skipped')),
    ('L6', re.compile(r'Previous TDLib instance of bot (\S+) was closed')),
    ('requested', re.compile(r'Graceful restart of TDLib instance of bot (\S+) was requested')),
    ('cancel', re.compile(r'Cancel graceful restart of TDLib instance: (.+)$')),
    ('failed', re.compile(r'Failed to restart TDLib instance of bot (\S+): (.+)$')),
    ('sc_change', re.compile(r'Change session_count from (\d+) to (\d+)')),
    ('sc', re.compile(r'\[session_count:(\d+)\]')),
    ('test_count', re.compile(r'TDLIB_TEST_SESSION_COUNT=(\d+): acting as if the server allowed (\d+) main sessions')),
    ('option_error', re.compile(r'Failed to set an option of hot handovers')),
    # lines that a run never causes: the new instance was closed after it was authorized, so the server closed the old
    # one instead of L5 (ClientManager.cpp:1061); the slot pointer of the bot is broken (Client.cpp:9301); the new
    # instance failed to start and was created again (ClientManager.cpp:1053); a restart is stuck (ClientManager.cpp:316)
    ('old_closed', re.compile(r'Close the old TDLib instance of bot (\S+), because the new one was closed')),
    ('slot_error', re.compile(r'Failed to read the database slot of bot (\S+): (.+)$')),
    ('recreated', re.compile(r'Create the new TDLib instance of bot (\S+) again')),
    ('restart_stuck', re.compile(r'Restart of TDLib instance of bot (\S+) lasts for ' + NUM + r' seconds in state (\S+)')),
]
BOT_KINDS = ('L0', 'L7', 'L8', 'L1', 'L2', 'L3', 'L4', 'route', 'cold', 'L5', 'L6', 'requested', 'failed',
             'old_closed', 'slot_error', 'recreated', 'restart_stuck')
UNEXPECTED_KINDS = ('old_closed', 'slot_error', 'recreated', 'restart_stuck', 'option_error')
HOT_KINDS = ('L8', 'L1', 'L2', 'L3', 'L4', 'route', 'L5', 'L6')
# plan section 11.6, criterion 7; the run is aborted at the first line with one of ABORT
FORBIDDEN = ['AUTH_KEY_', 'Logging out', 'Destroy auth key', 'Invalidate main key', 'Truncate', 'CRC',
             'from on updates_differenceTooLong', 'from updatePtsChanged', 'PTS changes from', 'PTS decreases from',
             'Lost promise', 'Failed to initialize']
ABORT = ['AUTH_KEY_', 'Logging out']
LOG_PREFIX = re.compile(r'^\[\s*(\d+)\]\[t\s*(\d+)\]\[(\d+\.\d+)\]\[([^\]]*)\]((?:\[[#!&][^\]]*\])*)\t(.*)$')
# TDLib writes the lines of the levels FATAL and ERROR (red), WARNING (yellow) and INFO (cyan) to stderr between color
# codes (TD:tdutils/td/utils/logging.cpp:207-227), so every line of docker logs at verbosity 2 has them
ANSI_COLOR = re.compile(r'\x1b\[[0-9;]*m')
LOG_COLORS = {0: '\x1b[1;31m', 1: '\x1b[1;31m', 2: '\x1b[1;33m', 3: '\x1b[1;36m'}
BLOCKED_TEXT = 'bot was blocked by the user'  # USER_IS_BLOCKED (telegram-bot-api/Client.cpp)
PROBE_KINDS = ('getMe', 'getChatC', 'getChatU', 'action', 'msgC')
# sendChatAction to one chat at most once per second, one at a time; the baseline median of the request latency comes
# from this mix (2 getMe, 1 getChat of C and 1 of U per 4 s answered by the server itself, 4 chat actions and 0.4
# messages over the network), so it must not change
ACTION_INTERVAL = 1.0
# the manual prompt of handover k and of the pre-run check (k=0): T's button message to U and the console line, on which
# the owner or the owner's automation (hh-user) acts
PROMPT_TEXT = 'handover %d: when the harness says NOW, send m%d, press b%d, then block and unblock the bot'
NOW_TEXT = 'NOW: send m%d to the bot, press b%d, then block and unblock the bot'
PRE_CHECK_ACTIONS = ('m0', 'b0', 'block', 'unblock')
NOT_SENT = 'not sent: the bot under test is being logged out'


class SetupError(Exception):
    pass


class Abort(Exception):
    pass


class RunFailed(Exception):
    pass


# ------------------------------------------------------------------------------------------------ secrets and output
class Redactor:
    """Replaces the secrets of the run and everything that looks like a bot token."""

    def __init__(self):
        self.values = []

    def add(self, value):
        if value and len(value) >= 8 and value not in self.values:
            self.values.append(value)
            self.values.sort(key=len, reverse=True)

    def __call__(self, text):
        for value in self.values:
            if value in text:
                text = text.replace(value, '<redacted>')
        return TOKEN_RE.sub('<token>', text)


REDACT = Redactor()
START = time.time()
OUT_LOCK = threading.Lock()


def say(fmt, *args):
    text = fmt % args if args else fmt
    with OUT_LOCK:
        sys.stdout.write('[%8.3f] %s\n' % (time.time() - START, REDACT(text)))
        sys.stdout.flush()


class Events:
    """The events of a run, one JSON object per line, redacted before they are kept or written."""

    def __init__(self, path=None):
        self.lock = threading.Lock()
        self.lines = []
        self.file = open(path, 'a', encoding='utf-8') if path else None

    def emit(self, ev, **fields):
        record = {'t': round(fields.pop('t', time.time()), 6), 'ev': ev}
        record.update(fields)
        line = REDACT(json.dumps(record, ensure_ascii=False))
        with self.lock:
            self.lines.append(json.loads(line))
            if self.file is not None:
                self.file.write(line + '\n')
                self.file.flush()

    def close(self):
        with self.lock:
            if self.file is not None:
                self.file.close()
                self.file = None


def scan_secrets(directory, values):
    """Returns the files of the directory, which contain one of the values; such files are redacted in place."""
    found = []
    values = [v for v in values if v and len(v) >= 8]
    for root, _, files in os.walk(directory):
        for name in files:
            path = os.path.join(root, name)
            try:
                with open(path, 'rb') as f:
                    data = f.read()
            except OSError:
                continue
            hit = False
            for value in values:
                raw = value.encode()
                if raw in data:
                    hit = True
                    data = data.replace(raw, b'<redacted>')
            if hit:
                found.append(path)
                with open(path, 'wb') as f:
                    f.write(data)
    return found


# ------------------------------------------------------------------------------------------------ environment file
def read_env_file(path):
    env = {}
    with open(path, encoding='utf-8') as f:
        for line in f:
            line = line.rstrip('\r\n')
            if not line or line.lstrip().startswith('#') or '=' not in line:
                continue
            name, value = line.split('=', 1)
            env[name.strip()] = value
    return env


def check_env(env, need_inflight_url=False):
    """Validates the environment file of run_tests.sh without printing its values; refuses production bots."""
    problems = []
    # as handover/run_tests.sh check: the list of production bots is required ('none' if there are none)
    for name in ('HARNESS_API_ID', 'HARNESS_API_HASH', 'HARNESS_BOT_TOKEN', 'HARNESS_POSTER_TOKEN', 'HARNESS_CHAT_ID',
                 'HARNESS_USER_ID', 'HARNESS_PRODUCTION_BOT_IDS'):
        if not env.get(name):
            problems.append('missing: ' + name)
    if problems:
        raise SetupError('; '.join(problems))
    t, p = env['HARNESS_BOT_TOKEN'], env['HARNESS_POSTER_TOKEN']
    if not TOKEN_FULL_RE.match(t):
        problems.append("HARNESS_BOT_TOKEN isn't a bot token")
    if not TOKEN_FULL_RE.match(p):
        problems.append("HARNESS_POSTER_TOKEN isn't a bot token")
    if t.split(':')[0] == p.split(':')[0]:
        problems.append('the bot under test and the poster must be different bots')
    for prod in env.get('HARNESS_PRODUCTION_BOT_IDS', '').split(','):
        prod = prod.strip()
        if prod in ('', 'none'):
            continue
        if not re.match(r'^[0-9]+$', prod):
            problems.append("HARNESS_PRODUCTION_BOT_IDS: an entry isn't a bot identifier")
            continue
        if prod == t.split(':')[0]:
            problems.append('REFUSED: the bot under test is a production bot')
        if prod == p.split(':')[0]:
            problems.append('REFUSED: the poster is a production bot')
    if not re.match(r'^[0-9]+$', env['HARNESS_API_ID']):
        problems.append('HARNESS_API_ID must be a number')
    if not re.match(r'^[0-9a-f]{32}$', env['HARNESS_API_HASH']):
        problems.append('HARNESS_API_HASH must be 32 hex digits')
    if not re.match(r'^-100[0-9]+$', env['HARNESS_CHAT_ID']):
        problems.append('HARNESS_CHAT_ID must be -100...')
    if not re.match(r'^[0-9]+$', env['HARNESS_USER_ID']):
        problems.append('HARNESS_USER_ID must be a number')
    if need_inflight_url and not env.get('HARNESS_INFLIGHT_URL'):
        problems.append("HARNESS_INFLIGHT_URL isn't set")
    if problems:
        raise SetupError('; '.join(problems))


# ------------------------------------------------------------------------------------------------ HTTP
_DIRECT = urllib.request.build_opener(urllib.request.ProxyHandler({}))
ApiResult = collections.namedtuple('ApiResult', 'code ok result err ts lat')


def is_local_url(url):
    host = urllib.parse.urlsplit(url).hostname or ''
    return host in ('127.0.0.1', 'localhost', '::1')


def http_request(url, data=None, headers=None, timeout=30.0):
    """Returns (HTTP status, body, error text); the status is 0 without an answer. Error texts never contain the URL."""
    opener = _DIRECT if is_local_url(url) else urllib.request.build_opener()
    request = urllib.request.Request(url, data=data, headers=headers or {})
    try:
        with opener.open(request, timeout=timeout) as response:
            return response.status, response.read(), ''
    except urllib.error.HTTPError as e:
        try:
            body = e.read()
        except Exception:  # noqa: BLE001 - any failure to read the body of an error
            body = b''
        return e.code, body, 'HTTP %d' % e.code
    except Exception as e:  # noqa: BLE001 - network errors and timeouts
        reason = getattr(e, 'reason', e)
        return 0, b'', '%s: %s' % (type(e).__name__, reason)


def multipart(fields, files):
    boundary = '----hh' + secrets.token_hex(12)
    parts = []
    for name, value in fields.items():
        parts.append(('--%s\r\nContent-Disposition: form-data; name="%s"\r\n\r\n%s\r\n' %
                      (boundary, name, value)).encode())
    for name, (filename, data) in files.items():
        parts.append(('--%s\r\nContent-Disposition: form-data; name="%s"; filename="%s"\r\n'
                      'Content-Type: application/octet-stream\r\n\r\n' % (boundary, name, filename)).encode())
        parts.append(data)
        parts.append(b'\r\n')
    parts.append(('--%s--\r\n' % boundary).encode())
    return b''.join(parts), 'multipart/form-data; boundary=' + boundary


class BotApi:
    """A Bot API endpoint; the token is only in the path of the requests. Once closed, it sends only a forced request
    (logOut) and answers the others with NOT_SENT; active counts the requests in progress."""

    def __init__(self, base, token):
        self.base = base.rstrip('/')
        self.token = token
        self.lock = threading.Lock()
        self.active = 0
        self.closed = False

    def call(self, method, params=None, timeout=30.0, files=None, force=False):
        with self.lock:
            if self.closed and not force:
                return ApiResult(0, False, None, NOT_SENT, time.time(), 0.0)
            self.active += 1
        try:
            return self.send(method, params, timeout, files)
        finally:
            with self.lock:
                self.active -= 1

    def send(self, method, params, timeout, files):
        url = '%s/bot%s/%s' % (self.base, self.token, method)
        params = {k: v for k, v in (params or {}).items() if v is not None}
        if files:
            body, ctype = multipart(params, files)
        else:
            body = urllib.parse.urlencode(params).encode()
            ctype = 'application/x-www-form-urlencoded'
        ts = time.time()
        code, raw, err = http_request(url, body, {'Content-Type': ctype}, timeout)
        lat = time.time() - ts
        ok = False
        result = None
        if raw:
            try:
                answer = json.loads(raw.decode('utf-8'))
                ok = bool(answer.get('ok'))
                result = answer.get('result')
                if not ok:
                    err = '%s %s' % (answer.get('error_code', code), answer.get('description', ''))
            except ValueError:
                err = err or 'invalid JSON'
        elif not err:
            err = 'empty answer'
        return ApiResult(code, ok, result, '' if ok else REDACT(err), ts, lat)


def stat_request(base, token, query, timeout=10.0):
    """A request to the statistics port; its pages contain the tokens of bots, so they are never kept."""
    return http_request(base + query, headers={'Authorization': 'Bearer ' + token}, timeout=timeout)


# the server totals of the detector of missing messages of private chats and basic groups (METRICS.md, "Missing
# messages"), which are exported for every phase and cause
MISSING_MESSAGES = 'tgbotapi_missing_messages_total'
RECOVERED_MESSAGES = 'tgbotapi_recovered_messages_total'
# the messages, which the detector received, by source (without labels before the release with the sources); a flat
# value while messages arrive means, that it is blind
CHECKED_MESSAGES = 'tgbotapi_checked_messages_total'
CHECKED_SOURCES = ('send_succeeded', 'new_incoming', 'new_outgoing', 'dropped')
# the messages, which the detector received again, by phase: in the overlap mostly the copies of the second instance;
# in the normal phase a message, which TDLib delivered twice (the duplicate-safety metric of td-patch 0005)
REPEATED_MESSAGES = 'tgbotapi_repeated_messages_total'
# private messages received or sent in this time after the first metrics of a run may be counted before them
CHECKED_MARGIN = 5.0
MESSAGE_GAP_LABELS = [(phase, cause) for phase in ('normal', 'overlap', 'restart')
                      for cause in ('unseen', 'retired_drop')]
METRIC_LINE = re.compile(r'^([a-zA-Z_:][a-zA-Z0-9_:]*)(?:\{(.*)\})?\s+(\S+)$')
METRIC_LABEL = re.compile(r'([a-zA-Z_][a-zA-Z0-9_]*)="((?:[^"\\]|\\.)*)"')


def parse_metrics(text):
    result = {}
    for line in text.splitlines():
        if not line or line.startswith('#'):
            continue
        m = METRIC_LINE.match(line)
        if m is None:
            continue
        labels = dict(METRIC_LABEL.findall(m.group(2) or ''))
        try:
            result[(m.group(1), tuple(sorted(labels.items())))] = float(m.group(3))
        except ValueError:
            pass
    return result


def metric_key(name, labels):
    return name + ('{' + ','.join('%s=%s' % kv for kv in labels) + '}' if labels else '')


# ------------------------------------------------------------------------------------------------ log lines
def strip_colors(line):
    return ANSI_COLOR.sub('', line)


def parse_log_line(line):
    """Parses a line of the server's log (the TDLib log format, with or without its color codes); kind is the id of the
    line, or None."""
    line = strip_colors(line.rstrip('\r\n'))
    if not line:
        return None
    rec = {'raw': line, 't': None, 'file': '', 'tag': '', 'actor': '', 'text': line, 'kind': None, 'm': (),
           'bot': None}
    p = LOG_PREFIX.match(line)
    if p is not None:
        rec['t'] = float(p.group(3))
        rec['file'] = p.group(4)
        for item in re.findall(r'\[([#!&])([^\]]*)\]', p.group(5)):
            if item[0] == '#':
                rec['tag'] = item[1]
            elif item[0] == '!':
                rec['actor'] = item[1]
        rec['text'] = p.group(6)
    for kind, pattern in LOG_PATTERNS:
        m = pattern.search(rec['text'])
        if m is not None:
            rec['kind'] = kind
            rec['m'] = m.groups()
            if kind in BOT_KINDS:
                rec['bot'] = m.group(1)
            break
    return rec


def get_tag_bot(tag):
    """Returns the bot identifier of the log tag of a line of a bot: the tag is '<bot id>.<number of the TDLib
    instance>' (RESTARTS.md, "Log messages"), or '<bot id>' in the logs of older servers."""
    return tag.split('.', 1)[0]


def is_forbidden(line):
    return [s for s in FORBIDDEN if s in line]


def is_abort(line):
    return any(s in line for s in ABORT)


class LiveState:
    """The parsed log lines of a running server, for the orchestration."""

    def __init__(self):
        self.cond = threading.Condition()
        self.records = []
        self.abort_reason = None

    def add(self, rec):
        with self.cond:
            self.records.append(rec)
            self.cond.notify_all()

    def mark(self):
        with self.cond:
            return len(self.records)

    def find(self, start, kinds, labels=None):
        for rec in self.records[start:]:
            if rec['kind'] in kinds and (labels is None or rec['bot'] is None or rec['bot'] in labels):
                return rec
        return None

    def wait(self, predicate, timeout):
        deadline = time.time() + timeout
        with self.cond:
            while True:
                if self.abort_reason:
                    raise Abort(self.abort_reason)
                result = predicate()
                if result is not None:
                    return result
                left = deadline - time.time()
                if left <= 0:
                    return None
                self.cond.wait(min(left, 0.2))


# ------------------------------------------------------------------------------------------------ backends
SERVER_DIR = '/var/lib/telegram-bot-api'
# variables that --server-env must not set: secrets; the verbosity and the log (3 and higher logs requests and updates
# with their contents, another log file hides the lines from docker logs); what is tested (the flag, --local, the
# directories and ports of the image, the fake count of its option)
SERVER_ENV_REFUSED = ('TELEGRAM_API_ID', 'TELEGRAM_API_HASH', 'TELEGRAM_HTTP_STAT_TOKEN', 'TELEGRAM_VERBOSITY',
                      'TELEGRAM_LOG', 'TELEGRAM_TDLIB_RESTART_HOT_HANDOVER', 'TELEGRAM_LOCAL', 'TELEGRAM_DIR',
                      'TELEGRAM_TEMP_DIR', 'TELEGRAM_HTTP_PORT', 'TELEGRAM_HTTP_STAT_PORT', 'TDLIB_TEST_SESSION_COUNT')


def docker_run_argv(docker, name, image, env_file, http_port, stat_port, volume):
    """The docker run command: every secret is in the environment file, never on the command line."""
    return [docker, 'run', '-d', '--name', name, '--stop-timeout', '60', '--env-file', env_file,
            '-p', '127.0.0.1:%d:8081' % http_port, '-p', '127.0.0.1:%d:8082' % stat_port,
            '-v', '%s:%s' % (volume, SERVER_DIR), image]


def write_env_file(path, values):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, 'w', encoding='utf-8') as f:
        for name, value in values.items():
            if '\n' in str(value) or '\r' in str(value):
                raise SetupError('the value of %s contains a line break' % name)
            f.write('%s=%s\n' % (name, value))


def port_is_free(port):
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        # connections in TIME_WAIT of a previous run don't keep the port from being published
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            s.bind(('127.0.0.1', port))
            return True
        except OSError:
            return False


class DockerBackend:
    """The server in a container of the test image; a fresh volume per run, so that the server's session_count comes
    from the first config of this run (TDLib doesn't reload the config at a start; the expiry is up to 1 h)."""

    def __init__(self, docker, image, name, http_port, stat_port, keep_volume=False):
        self.docker = docker
        self.image = image
        self.name = name
        self.volume = name + '-data'
        self.http_port = http_port
        self.stat_port = stat_port
        self.keep_volume = keep_volume
        self.proc = None
        self.started = False
        self.attempted = False

    def describe(self):
        # the commit, from which handover/run_tests.sh server-build built the image (its label source_commit)
        try:
            p = subprocess.run([self.docker, 'image', 'inspect', '-f', '{{index .Config.Labels "source_commit"}}',
                                self.image], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=60)
            commit = p.stdout.decode('utf-8', 'replace').strip() if p.returncode == 0 else ''
        except (OSError, subprocess.SubprocessError):
            commit = ''
        return {'backend': 'docker', 'image': self.image, 'container': self.name, 'volume': self.volume,
                'source_commit': commit if re.match(r'^[0-9a-f]{7,40}$', commit) else 'unknown'}

    def refuse_parallel_runs(self):
        """Two TDLib instances of the bot under test must never run at once: refuse while a container of a server test,
        of this image or of the harness image runs (the same checks as the lock of handover/run_tests.sh, which a direct
        run doesn't take; under the runner they pass, because this run's container isn't started yet)."""
        harness_image = os.environ.get('HH_IMAGE') or 'handover-harness:latest'
        for what in ('name=hh-server-', 'ancestor=' + self.image, 'ancestor=' + harness_image):
            try:
                p = subprocess.run([self.docker, 'ps', '-q', '--filter', what], stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, timeout=60)
            except (OSError, subprocess.SubprocessError) as e:
                raise SetupError('docker ps failed: %s' % e)
            if p.returncode != 0:
                raise SetupError('docker ps failed: ' + REDACT(p.stderr.decode('utf-8', 'replace').strip()))
            if p.stdout.strip():
                raise SetupError('a container (docker ps --filter %s) is still running; never run two tests at once'
                                 % what)

    def start(self, server_env):
        for port in (self.http_port, self.stat_port):
            if not port_is_free(port):
                raise SetupError('the local port %d is in use' % port)
        self.refuse_parallel_runs()
        tmp = tempfile.mkdtemp(prefix='hh-server-env-')
        try:
            path = os.path.join(tmp, 'server.env')
            write_env_file(path, server_env)
            argv = docker_run_argv(self.docker, self.name, self.image, path, self.http_port, self.stat_port,
                                   self.volume)
            say('docker run %s (the environment is in a temporary file of mode 600)', self.name)
            self.attempted = True
            p = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=180)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
        if p.returncode != 0:
            raise SetupError('docker run failed: ' + REDACT(p.stderr.decode('utf-8', 'replace').strip()))
        self.started = True
        return self.http_port, self.stat_port

    def log_lines(self):
        self.proc = subprocess.Popen([self.docker, 'logs', '-f', self.name], stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT)
        for raw in self.proc.stdout:
            yield raw.decode('utf-8', 'replace').rstrip('\r\n')
        self.proc.wait()

    def stop(self):
        if self.started:
            say('docker stop %s', self.name)
            subprocess.run([self.docker, 'stop', '-t', '60', self.name], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=180)

    def cleanup(self):
        if not self.attempted:
            return
        # also a container that was created, but didn't start
        subprocess.run([self.docker, 'rm', '-f', self.name], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       timeout=120)
        if self.keep_volume:
            say('kept the volume %s (it contains the database and the key of the bot under test)', self.volume)
        else:
            subprocess.run([self.docker, 'volume', 'rm', '-f', self.volume], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=120)


class MockBackend:
    """The mock server in this process (dry mode)."""

    def __init__(self, fault='', timings=None):
        self.fault = fault
        self.timings = timings
        self.mock = None
        self.lines = queue.Queue()

    def describe(self):
        return {'backend': 'mock', 'fault': self.fault}

    def start(self, server_env):
        self.mock = MockServer(server_env, self.lines.put, fault=self.fault, timings=self.timings)
        self.mock.start()
        return self.mock.http_port, self.mock.stat_port

    def log_lines(self):
        while True:
            line = self.lines.get()
            if line is None:
                return
            yield line

    def stop(self):
        if self.mock is not None:
            self.mock.shutdown()
            self.lines.put(None)

    def cleanup(self):
        pass


# ------------------------------------------------------------------------------------------------ the live run
class ServerTest:
    def __init__(self, args, env, backend, out_dir, stat_token=None):
        self.args = args
        self.backend = backend
        self.out_dir = out_dir
        self.t_token = env['HARNESS_BOT_TOKEN']
        self.p_token = env['HARNESS_POSTER_TOKEN']
        self.api_id = env['HARNESS_API_ID']
        self.api_hash = env['HARNESS_API_HASH']
        self.bot_id = self.t_token.split(':')[0]
        self.labels = (self.bot_id, self.bot_id + '_test')
        self.chat_id = int(env['HARNESS_CHAT_ID'])
        self.user_id = int(env.get('HARNESS_USER_ID') or 0)
        self.inflight_url = env.get('HARNESS_INFLIGHT_URL', '') if args.inflight != 'upload' else ''
        if args.inflight == 'url' and not self.inflight_url:
            raise SetupError("--inflight=url needs HARNESS_INFLIGHT_URL")
        self.stat_token = stat_token or secrets.token_urlsafe(24)
        for value in (self.t_token, self.p_token, self.api_hash, self.stat_token):
            REDACT.add(value)
        self.tag = secrets.token_hex(3)
        self.events = Events(os.path.join(out_dir, 'events.jsonl'))
        self.log_path = os.path.join(out_dir, 'server.log')
        self.state = LiveState()
        self.follower_done = threading.Event()
        self.last_lines = collections.deque(maxlen=8)
        self.stop = threading.Event()
        self.pool = concurrent.futures.ThreadPoolExecutor(max_workers=64)
        self.threads = []
        self.dense_from = float('inf')
        self.dense_until = float('-inf')
        self.post_times = []
        self.post_lock = threading.Lock()
        self.post_n = 0
        self.msg_counter = itertools.count(1)  # numbers of T's messages, used from the threads of the pool
        self.last_trigger = 0.0
        self.last_handover_end = 0.0
        self.exports_message_gaps = False  # the server exports the metrics of missing messages
        self.inflight_threads = []
        self.cloud = args.cloud_api_url or CLOUD_API
        # the start: the first getUpdates of T and of P have returned; T received a sync post of P
        self.updates_started = threading.Event()
        self.observer_started = threading.Event()
        self.sync_received = threading.Event()
        self.sync_re = re.compile(r'^sync \d+ %s$' % self.tag)
        # the server answered getMe: T is logged in; from logging_out on the server's lines go to server-logout.log
        self.ready = False
        self.logging_out = threading.Event()
        self.logout_log_path = os.path.join(out_dir, 'server-logout.log')
        self.logout_log = None
        self.last_line_at = time.time()

    # ---------------------------------------------------------------- setup
    def server_env(self):
        a = self.args
        env = collections.OrderedDict()
        env['TELEGRAM_API_ID'] = self.api_id
        env['TELEGRAM_API_HASH'] = self.api_hash
        env['TELEGRAM_HTTP_STAT_TOKEN'] = self.stat_token
        if a.expect != 'cold':
            # a cold run tests the usual restart, which the server makes only without the option
            env['TELEGRAM_TDLIB_RESTART_HOT_HANDOVER'] = 'true'
        env['TELEGRAM_TDLIB_RESTART_COOLDOWN_SECONDS'] = str(a.cooldown_seconds)
        # WARNING lines; the verbosity 3 and higher logs requests with secrets
        env['TELEGRAM_VERBOSITY'] = '2'
        if a.fake_session_count > 0:
            env['TDLIB_TEST_SESSION_COUNT'] = str(a.fake_session_count)
        if a.test_hooks:
            env['TELEGRAM_BOT_API_TEST_HOOKS'] = a.test_hooks
        for item in a.server_env or []:
            name, _, value = item.partition('=')
            if not re.match(r'^(TELEGRAM|TDLIB)_[A-Z0-9_]+$', name) or name in SERVER_ENV_REFUSED:
                raise SetupError('--server-env takes TELEGRAM_<NAME>=<value> of a non-secret option, which doesn\'t '
                                 'change what is tested or what is logged: not %s' % ', '.join(SERVER_ENV_REFUSED))
            env[name] = value
        return env

    def follow_logs(self):
        try:
            self.read_logs()
        finally:
            self.follower_done.set()

    def read_logs(self):
        try:
            self.read_lines()
        finally:
            if self.logout_log is not None:
                self.logout_log.close()

    def read_lines(self):
        with open(self.log_path, 'a', encoding='utf-8') as log:
            for line in self.backend.log_lines():
                # server.log keeps the color codes of docker logs; the parser strips them
                line = REDACT(line)
                self.last_line_at = time.time()
                if self.logging_out.is_set():
                    # from the end-of-run logOut on, which logs 'Logging out': kept apart, not checked
                    if self.logout_log is None:
                        self.logout_log = open(self.logout_log_path, 'a', encoding='utf-8')
                    self.logout_log.write(line + '\n')
                    self.logout_log.flush()
                    continue
                log.write(line + '\n')
                log.flush()
                self.last_lines.append(strip_colors(line))
                rec = parse_log_line(line)
                if rec is None:
                    continue
                if is_abort(line) and not self.state.abort_reason:
                    self.state.abort_reason = 'the server logged: ' + rec['raw'][:300]
                    say('ABORT: %s', self.state.abort_reason)
                if rec['kind'] is not None:
                    self.state.add(rec)
                elif is_forbidden(line):
                    with self.state.cond:
                        self.state.cond.notify_all()

    def thread(self, target, *args):
        t = threading.Thread(target=self.guard, args=(target,) + args, daemon=True)
        t.start()
        self.threads.append(t)
        return t

    def guard(self, target, *args):
        try:
            return target(*args)
        except Exception as e:  # noqa: BLE001 - a failed helper thread is reported, the run goes on
            self.events.emit('run_error', what='thread %s: %s' % (target.__name__, REDACT(repr(e))))
            say('ERROR in %s: %s', target.__name__, repr(e))

    def check(self):
        if self.state.abort_reason:
            raise Abort(self.state.abort_reason)

    def sleep_until(self, t):
        while True:
            self.check()
            left = t - time.time()
            if left <= 0:
                return
            time.sleep(min(left, 0.1))

    # ---------------------------------------------------------------- requests of T
    def t_call(self, kind, method, params=None, timeout=60.0, files=None, k=0, text=None):
        r = self.t_api.call(method, params, timeout=timeout, files=files)
        if r.err == NOT_SENT:
            return r  # not sent after the end of the run: no request
        fields = {'text': text} if text is not None else {}
        self.events.emit('req', kind=kind, k=k, ts=round(r.ts, 6), te=round(r.ts + r.lat, 6), lat=round(r.lat, 6),
                         code=r.code, ok=int(r.ok), err=r.err, **fields)
        return r

    def probe(self, kind, k=0):
        if kind == 'getMe':
            return self.t_call(kind, 'getMe')
        if kind == 'getChatC':
            return self.t_call(kind, 'getChat', {'chat_id': self.chat_id})
        if kind == 'getChatU':
            return self.t_call(kind, 'getChat', {'chat_id': self.user_id})
        if kind == 'action':
            return self.t_call(kind, 'sendChatAction', {'chat_id': self.user_id or self.chat_id, 'action': 'typing'})
        if kind in ('msgC', 'first-msgC'):
            text = '%s %d %s' % ('load' if kind == 'msgC' else 'after', next(self.msg_counter), self.tag)
            return self.t_call(kind, 'sendMessage', {'chat_id': self.chat_id, 'text': text,
                                                     'disable_notification': 'true'}, k=k, text=text)
        if kind == 'fileop':
            data = os.urandom(256 * 1024)
            caption = 'f%d %s' % (k, self.tag)
            return self.t_call(kind, 'sendDocument', {'chat_id': self.chat_id, 'caption': caption,
                                                      'disable_notification': 'true'},
                               files={'document': ('file-%d.bin' % k, data)}, timeout=300, k=k, text=caption)
        raise ValueError(kind)

    def submit(self, fn, *args):
        try:
            self.pool.submit(self.guard, fn, *args)
        except RuntimeError:
            pass  # the pool is shut down at the end of the run

    def load_loop(self):
        a = self.args
        i = 0
        now = time.time()
        next_probe = now
        next_msg = now + 5
        while not self.stop.is_set():
            now = time.time()
            dense = self.dense_from <= now <= self.dense_until
            if now >= next_probe:
                kinds = ('getMe', 'getChatC', 'getMe', 'getChatU') if self.user_id else ('getMe', 'getChatC')
                self.submit(self.probe, kinds[i % len(kinds)])
                i += 1
                next_probe = now + (a.probe_interval_seconds if dense else a.load_interval_seconds)
            if a.message_interval_seconds > 0 and now >= next_msg:
                self.submit(self.probe, 'msgC')
                next_msg = now + a.message_interval_seconds
            self.stop.wait(max(0.005, min(0.05, next_probe - time.time())))

    def action_loop(self):
        """Chat actions one at a time and at most once per second, from the start time of one request to that of the next
        (the times of the events): actions held by a restart don't reach Telegram together afterwards; after a 429 the
        next one waits for its retry_after."""
        next_t = time.time()
        while not self.stop.is_set():
            left = next_t - time.time()
            if left > 0:
                # the wait can end a little early: check the time again
                self.stop.wait(left)
                continue
            r = self.guard(self.probe, 'action')
            next_t = (r.ts if r is not None else time.time()) + ACTION_INTERVAL
            m = re.search(r'retry after (\d+)', r.err) if r is not None and r.code == 429 else None
            if m:
                next_t = max(next_t, time.time() + int(m.group(1)))

    def updates_loop(self):
        # the first call confirms the updates of earlier runs: the server drops all but the last one and returns it
        # (offset -1, telegram-bot-api/Client.cpp do_get_updates); P posts only after it has returned, and a post of the
        # run that it skipped anyway is counted as foreign by the analysis
        offset = 0
        r = self.t_api.call('getUpdates', {'offset': -1, 'timeout': 0}, timeout=30)
        fields = {'ok': int(r.ok), 'code': r.code, 'skipped': 0}
        if r.ok and r.result:
            u = r.result[-1]
            offset = u['update_id'] + 1
            fields.update(skipped=len(r.result), last=offset - 1)
            m = u.get('channel_post') or u.get('edited_channel_post')
            if m:
                fields.update(chat=m['chat']['id'], mid=m['message_id'], text=(m.get('text') or '')[:64])
        self.events.emit('updates_start', **fields)
        self.updates_started.set()
        while not self.stop.is_set():
            r = self.t_api.call('getUpdates', {'offset': offset, 'timeout': self.args.poll_timeout_seconds,
                                               'allowed_updates': json.dumps(ALLOWED_UPDATES)},
                                timeout=self.args.poll_timeout_seconds + 30)
            if r.err == NOT_SENT:
                return
            if not r.ok:
                self.events.emit('req', kind='getUpdates', k=0, ts=round(r.ts, 6), te=round(r.ts + r.lat, 6),
                                 lat=round(r.lat, 6), code=r.code, ok=0, err=r.err)
                self.stop.wait(0.5)
                continue
            t = time.time()
            for u in r.result or []:
                offset = max(offset, u['update_id'] + 1)
                self.on_update(u, t)

    def on_update(self, u, t):
        fields = {'uid': u.get('update_id'), 't': t}
        if 'channel_post' in u or 'edited_channel_post' in u:
            m = u.get('channel_post') or u.get('edited_channel_post')
            fields.update(kind='post' if 'channel_post' in u else 'edit', chat=m['chat']['id'], mid=m['message_id'],
                          text=(m.get('text') or m.get('caption') or '')[:64])
            if m['chat']['id'] == self.chat_id and self.sync_re.match(m.get('text') or ''):
                self.sync_received.set()
        elif 'message' in u:
            m = u['message']
            text = m.get('text') or ''
            km = re.match(r'^m(\d+)$', text.strip())
            fields.update(kind='dm' if m['chat']['id'] == self.user_id else 'message', chat=m['chat']['id'],
                          mid=m['message_id'], text=text[:64], k=int(km.group(1)) if km else 0)
        elif 'callback_query' in u:
            q = u['callback_query']
            data = q.get('data') or ''
            km = re.match(r'^b(\d+)$', data)
            fields.update(kind='cb', qid=str(q['id']), text=data[:64], k=int(km.group(1)) if km else 0)
            say('button %s pressed', data)
            self.submit(self.t_call, 'answer', 'answerCallbackQuery', {'callback_query_id': q['id'],
                                                                        'text': data + ' received'})
        elif 'my_chat_member' in u or 'chat_member' in u:
            m = u.get('my_chat_member') or u.get('chat_member')
            fields.update(kind='member' if 'my_chat_member' in u else 'chat_member', chat=m['chat']['id'],
                          date=m.get('date', 0), old=m.get('old_chat_member', {}).get('status', ''),
                          new=m.get('new_chat_member', {}).get('status', ''))
            say('chat member update in %s: %s', m['chat']['id'], fields['new'])
        else:
            fields.update(kind='other', text=','.join(sorted(k for k in u if k != 'update_id')))
        self.events.emit('upd', **fields)

    # ---------------------------------------------------------------- the poster P
    def poster_loop(self):
        next_periodic = time.time() + 1
        while not self.stop.is_set():
            now = time.time()
            due = False
            with self.post_lock:
                if self.post_times and self.post_times[0] <= now:
                    self.post_times.pop(0)
                    due = True
            if not due and now >= next_periodic:
                due = True
                next_periodic = now + self.args.post_interval_seconds
            if due:
                self.post_n += 1
                threading.Thread(target=self.guard, args=(self.post, self.post_n), daemon=True).start()
            self.stop.wait(0.02)

    def synchronize(self):
        """Returns when T receives the posts of P: the first getUpdates of T and of P have returned, and T received a
        sync post of P, which is sent every 2 s. After a new login TDLib of T gets its update state only when its main
        session is connected, with PFS after its temporary key was bound, and doesn't deliver what was posted before:
        in both server-control runs of 2026-12-10 post #1, answered 1.66 s after getMe, while the main sessions of T
        bound their temporary keys 1.57-1.84 s after it, never arrived, and the first getUpdates skipped nothing."""
        a = self.args
        t0 = time.time()
        deadline = t0 + a.sync_timeout_seconds
        for started in (self.updates_started, self.observer_started):
            while not started.wait(0.2):
                self.check()
                if time.time() > deadline:
                    raise SetupError('the first getUpdates of the bot under test or of the poster took more than %d s'
                                     % a.sync_timeout_seconds)
        n = 0
        while not self.sync_received.is_set():
            self.check()
            if time.time() > deadline:
                raise SetupError("the bot under test received none of %d sync posts of the poster in %d s: are both "
                                 "administrators of the channel, and is the bot under test logged out of the cloud Bot "
                                 "API?" % (n, a.sync_timeout_seconds))
            n += 1
            r = self.p_api.call('sendMessage', {'chat_id': self.chat_id, 'text': 'sync %d %s' % (n, self.tag),
                                                'disable_notification': 'true'}, timeout=15)
            mid = r.result.get('message_id', 0) if r.ok and isinstance(r.result, dict) else 0
            self.events.emit('sync_send', n=n, mid=mid, ts=round(r.ts, 6), lat=round(r.lat, 6), code=r.code, err=r.err)
            self.sync_received.wait(2.0)
        self.events.emit('synced', n=n, after=round(time.time() - t0, 3))
        say('the bot under test receives the posts of the poster (%d sync posts, %.1f s)', n, time.time() - t0)

    def post_at(self, t):
        with self.post_lock:
            self.post_times.append(t)
            self.post_times.sort()

    def post(self, n):
        r = self.p_api.call('sendMessage', {'chat_id': self.chat_id, 'text': '#%d %s' % (n, self.tag),
                                            'disable_notification': 'true'}, timeout=15)
        mid = r.result.get('message_id', 0) if r.ok and isinstance(r.result, dict) else 0
        self.events.emit('p_send', n=n, mid=mid, ts=round(r.ts, 6), lat=round(r.lat, 6), code=r.code, err=r.err)
        if not r.ok:
            say('poster: #%d failed: %s', n, r.err)

    def observer_loop(self):
        offset = 0
        try:
            r = self.p_api.call('getUpdates', {'offset': -1, 'timeout': 0}, timeout=30)
        finally:
            # T sends to C only after this, so that it skips none of T's messages
            self.observer_started.set()
        if r.code == 409:
            self.events.emit('p_obs_disabled', code=409)
            say('observer: the poster bot has a webhook or another getUpdates consumer; copies in C are not checked')
            return
        if r.ok and r.result:
            offset = r.result[-1]['update_id'] + 1
        while not self.stop.is_set():
            r = self.p_api.call('getUpdates', {'offset': offset, 'timeout': 5,
                                               'allowed_updates': json.dumps(['channel_post', 'edited_channel_post'])},
                                timeout=20)
            if r.code == 409:
                self.events.emit('p_obs_disabled', code=409)
                say('observer: the poster bot has a webhook or another getUpdates consumer; copies are not checked')
                return
            if not r.ok:
                self.events.emit('p_obs_err', code=r.code, err=r.err)
                self.stop.wait(1.0)
                continue
            for u in r.result or []:
                offset = max(offset, u['update_id'] + 1)
                for field in ('channel_post', 'edited_channel_post'):
                    m = u.get(field)
                    if m and m['chat']['id'] == self.chat_id:
                        self.events.emit('p_obs', field=field, mid=m['message_id'],
                                         text=(m.get('caption') or m.get('text') or '')[:64])

    # ---------------------------------------------------------------- statistics port
    def stats_state(self):
        code, body, _ = stat_request(self.stat_base, self.stat_token, '/?id=' + self.bot_id)
        if code != 200:
            return None
        state = 'none'
        delayed = 0
        current = None
        for line in body.decode('utf-8', 'replace').splitlines():
            name, _, value = line.partition('\t')
            if name == 'id':
                current = value
            elif current == self.bot_id and name == 'tdlib_restart_state':
                state = value
            elif current == self.bot_id and name == 'tdlib_restart_delayed_query_count':
                delayed = int(value) if value.isdigit() else 0
        del body
        return state, delayed

    def metrics_snapshot(self):
        code, body, err = stat_request(self.stat_base, self.stat_token, '/metrics')
        if code != 200:
            self.events.emit('metrics_err', code=code, err=err)
            return None
        values = {}
        for (name, labels), value in parse_metrics(body.decode('utf-8', 'replace')).items():
            label_map = dict(labels)
            if name.startswith('tgbotapi_tdlib_') or label_map.get('bot') in self.labels:
                if name.startswith('tgbotapi_bot_requests_total') or name.startswith('tgbotapi_bot_updates_total') \
                        or 'restart' in name or 'uptime' in name or name.startswith('tgbotapi_tdlib_'):
                    values[metric_key(name, labels)] = value
            elif name in (MISSING_MESSAGES, RECOVERED_MESSAGES, CHECKED_MESSAGES, REPEATED_MESSAGES):
                values[metric_key(name, labels)] = value
                if name == MISSING_MESSAGES:
                    self.exports_message_gaps = True
        return values

    def metrics_loop(self):
        last = None
        last_state = None
        next_metrics = 0.0
        while not self.stop.is_set():
            now = time.time()
            dense = self.dense_from - 1 <= now <= self.dense_until + 2
            if now >= next_metrics:
                values = self.metrics_snapshot()
                if values is not None and values != last:
                    self.events.emit('metrics', v=values)
                    last = values
                next_metrics = now + (0.5 if dense else self.args.metrics_interval_seconds)
            if dense:
                st = self.stats_state()
                if st is not None and st != last_state:
                    self.events.emit('state', state=st[0], delayed=st[1])
                    last_state = st
            self.stop.wait(0.25 if dense else 0.5)

    def trigger(self, k):
        for attempt in range(10):
            self.check()
            ts = time.time()
            code, body, err = stat_request(self.stat_base, self.stat_token, '/?restart=' + self.bot_id)
            te = time.time()
            m = re.search(rb'tdlib_restart_requested\t(\d+)', body)
            n = int(m.group(1)) if m else 0
            del body
            # ts and te: the server logs 'Graceful restart ... was requested' while it handles the request, which
            # checks that the container's clock agrees with the host's
            self.events.emit('trigger', k=k, code=code, n=n, attempt=attempt, err=err, ts=round(ts, 6), te=round(te, 6))
            if code == 200 and n > 0:
                return
            if code in (401, 403):
                raise SetupError('the statistics port denied the restart request (HTTP %d)' % code)
            time.sleep(1.0)
        raise RunFailed("the server didn't accept the restart request of handover %d" % k)

    # ---------------------------------------------------------------- in-flight requests
    def inflight(self, k):
        caption = 'v%d %s' % (k, self.tag)
        if self.inflight_url:
            url = self.inflight_url + ('&' if '?' in self.inflight_url else '?') + 'hh=%s-%d' % (self.tag, k)
            what = 'sendVideo by URL'
            self.events.emit('inflight_start', k=k, what=what)
            r = self.t_call('inflight', 'sendVideo', {'chat_id': self.chat_id, 'video': url, 'caption': caption,
                                                      'supports_streaming': 'true', 'disable_notification': 'true'},
                            timeout=self.args.inflight_timeout_seconds, k=k)
        else:
            what = 'sendDocument %d MiB' % self.args.upload_mib
            self.events.emit('inflight_start', k=k, what=what)
            data = os.urandom(self.args.upload_mib * MIB)
            r = self.t_call('inflight', 'sendDocument', {'chat_id': self.chat_id, 'caption': caption,
                                                         'disable_notification': 'true'},
                            files={'document': ('inflight-%d.bin' % k, data)},
                            timeout=self.args.inflight_timeout_seconds,
                            k=k)
            del data
        mid = r.result.get('message_id', 0) if r.ok and isinstance(r.result, dict) else 0
        self.events.emit('inflight_done', k=k, ok=int(r.ok), code=r.code, err=r.err, mid=mid,
                         te=round(r.ts + r.lat, 6), dur=round(r.lat, 3))
        say('in-flight request %d (%s): %s after %.1f s', k, what, 'sent' if r.ok else 'FAILED ' + r.err, r.lat)

    def start_inflight(self, k):
        t = threading.Thread(target=self.guard, args=(self.inflight, k), daemon=True)
        t.start()
        self.inflight_threads.append(t)

    # ---------------------------------------------------------------- manual prompts
    def prompt_params(self, k):
        markup = json.dumps({'inline_keyboard': [[{'text': 'b%d' % k, 'callback_data': 'b%d' % k}]]})
        return {'chat_id': self.user_id, 'reply_markup': markup, 'text': PROMPT_TEXT % (k, k, k)}

    def pre_check(self):
        """The pre-run check of private updates (k=0), after the sync and before the first restart request: the prompt
        of a handover, T's button message and NOW: --prompt-lead-seconds and --now-delay-seconds later, and T must then
        receive m0, b0 and the chat member updates of the block and the unblock in --pre-check-timeout-seconds. It finds
        a missing or late actor, or a T that doesn't receive private updates, before the first restart. In both
        server-control runs on the VPS on 2026-12-11 the owner's agent acted about 41 s after the NOW line of handover
        5, after the run had ended, because its watcher got the output of the step only at its end, and that looked like
        lost private updates (handover/README.md, "Pre-run check and logOut")."""
        a = self.args
        if a.no_pre_check:
            self.events.emit('pre_check', result='skipped')
            say('pre-run check of private updates: skipped (--no-pre-check)')
            return
        since = time.time()
        say('pre-run check: the bot under test must receive the private updates of the owner before the first restart')
        r = self.t_call('prompt-msg', 'sendMessage', self.prompt_params(0), 60.0, None, 0)
        if not r.ok:
            raise SetupError("pre-run check: the bot under test couldn't send its button message to the owner (%s): has "
                             "the owner started the bot, and isn't the bot blocked?" % r.err)
        self.sleep_until(since + a.prompt_lead_seconds + a.now_delay_seconds)
        self.events.emit('prompt', k=0)
        t_now = time.time()
        say(NOW_TEXT, 0, 0)
        while True:
            self.check()
            if self.follower_done.is_set():
                raise SetupError('the server exited during the pre-run check; the last lines of its log:\n  ' +
                                 '\n  '.join(self.last_lines))
            with self.events.lock:
                updates = [e for e in self.events.lines if e['ev'] == 'upd']
            found = private_actions(updates, since)
            missing = [name for name in PRE_CHECK_ACTIONS if name not in found]
            if not missing:
                break
            if time.time() >= t_now + a.pre_check_timeout_seconds:
                self.events.emit('pre_check', result='missing', since=round(since, 6), missing=missing)
                raise SetupError(
                    "pre-run check: the bot under test didn't receive %s in %g s after the NOW line, although it "
                    "receives the posts of the channel. Check first that the owner acted on the NOW line in time: an "
                    "action made late, for example by an agent that gets the output of the step late, looks exactly "
                    "like a lost update. If the actions were made in time, another program may use the bot (another "
                    "server, the cloud Bot API): stop it, or revoke the token of the bot under test in @BotFather, set "
                    "the new one with 'handover/run_tests.sh set-secret HARNESS_BOT_TOKEN' and run the step again" %
                    (', '.join(missing), a.pre_check_timeout_seconds))
            time.sleep(0.2)
        after = max(found.values()) - t_now
        self.events.emit('pre_check', result='passed', since=round(since, 6), after=round(after, 3))
        say('pre-run check: passed; the bot under test received m0, b0, the block and the unblock (the last %.1f s after '
            'NOW)', after)

    # ---------------------------------------------------------------- one handover
    def handover(self, k):
        a = self.args
        expect_switch = ('cold', 'L4', 'failed')
        # time for the button message, the in-flight request and the probes before the restart request
        lead = max(a.prompt_lead_seconds, a.inflight_lead_seconds, 3.0) + 1.0
        t_trigger = max(time.time() + lead, self.last_trigger + a.interval_seconds)
        manual = a.manual_every > 0 and k % a.manual_every == 0 and self.user_id != 0
        if manual:
            self.sleep_until(t_trigger - a.prompt_lead_seconds)
            self.submit(self.t_call, 'prompt-msg', 'sendMessage', self.prompt_params(k), 60.0, None, k)
        self.sleep_until(t_trigger - a.inflight_lead_seconds)
        if a.inflight != 'none':
            self.start_inflight(k)
        self.sleep_until(t_trigger - 3.0)
        self.dense_from = t_trigger - 3.0
        self.dense_until = float('inf')
        self.post_at(t_trigger - 0.5)
        self.sleep_until(t_trigger)
        mark = self.state.mark()
        self.last_trigger = time.time()
        say('handover %d: restart requested', k)
        self.trigger(k)
        if manual:
            self.sleep_until(time.time() + a.now_delay_seconds)
            self.events.emit('prompt', k=k)
            say(NOW_TEXT, k, k)
        decision = self.state.wait(lambda: self.state.find(mark, ('L1', 'L2', 'L8', 'L7', 'pause'), self.labels), 30)
        now = time.time()
        for delay in (0.0, 0.5, 1.5):
            self.post_at(now + delay)
        if decision is None:
            raise RunFailed('handover %d: no decision line (L1, L2, L8, L7 or the pause) in 30 s after the request' % k)
        switch = self.state.wait(lambda: self.state.find(mark, expect_switch, self.labels), a.switch_timeout_seconds)
        if switch is None:
            raise RunFailed("handover %d: the bot wasn't switched in %d s" % (k, a.switch_timeout_seconds))
        now = time.time()
        self.dense_until = now + 3.0
        if switch['kind'] == 'failed':
            say('handover %d: the restart failed: %s', k, switch['m'][1])
            self.last_handover_end = time.time()
            return
        if switch['kind'] == 'L4':
            # requests go to the old instance until the new one is connected (the routing line), so the first requests
            # of the new instance are those after it; the probes stay dense until 2 s after it
            route = self.state.wait(lambda: self.state.find(mark, ('route', 'L5', 'old_closed'), self.labels),
                                    a.max_route_seconds + 5)
            if route is not None and route['kind'] == 'route':
                self.dense_until = max(self.dense_until, time.time() + 2.0)
            else:
                say('handover %d: no routing line in %g s after the switch', k, a.max_route_seconds + 5)
        self.submit(self.probe, 'first-msgC', k)
        self.submit(self.probe, 'fileop', k)
        if switch['kind'] == 'L4':
            # the server closes the old instance without L5 if the new one was closed after it was authorized
            closed = self.state.wait(lambda: self.state.find(mark, ('L5', 'old_closed'), self.labels),
                                     a.drain_timeout_seconds)
            if closed is None:
                raise RunFailed("handover %d: the retired instance wasn't closed in %d s" %
                                (k, a.drain_timeout_seconds))
            if closed['kind'] == 'old_closed':
                raise RunFailed('handover %d: the new instance was closed, and the server closed the old one' % k)
            self.state.wait(lambda: self.state.find(mark, ('L6',), self.labels), 10)
        self.last_handover_end = time.time()
        say('handover %d: done (%s)', k, switch['kind'])

    # ---------------------------------------------------------------- the whole run
    def wait_ready(self):
        deadline = time.time() + self.args.ready_timeout_seconds
        while time.time() < deadline:
            self.check()
            if self.follower_done.is_set():
                raise SetupError('the server exited; the last lines of its log:\n  ' + '\n  '.join(self.last_lines))
            r = self.t_api.call('getMe', timeout=30)
            if r.ok:
                self.ready = True
                self.events.emit('ready', username=(r.result or {}).get('username', ''))
                return
            if r.code == 401:
                raise SetupError('the server refused the token of the bot under test (401)')
            time.sleep(1.0)
        raise SetupError("the server didn't answer getMe in %d s" % self.args.ready_timeout_seconds)

    def run(self):
        a = self.args
        rc = None
        failed = False
        server_env = self.server_env()
        info = {'expect': a.expect, 'count': a.count, 'fake': a.fake_session_count, 'hooks': a.test_hooks or '',
                'interval': a.interval_seconds, 'inflight': a.inflight, 'upload_mib': a.upload_mib, 'bot': self.bot_id,
                'chat': self.chat_id, 'user': self.user_id, 'tag': self.tag, 'max_key': a.max_key_seconds,
                'max_cut': a.max_cut_seconds, 'max_route': a.max_route_seconds, 'name': a.name,
                'cloud': 'local' if a.cloud_api_url else 'telegram'}
        info.update(self.backend.describe())
        self.events.emit('start', **info)
        say('server test %s: expect %s, %d restarts, fake session count %s, test hooks %s, run tag %s', a.name,
            a.expect, a.count, a.fake_session_count or 'none', a.test_hooks or 'none', self.tag)
        follower = None
        try:
            http_port, stat_port = self.backend.start(server_env)
            self.t_api = BotApi('http://127.0.0.1:%d' % http_port, self.t_token)
            self.p_api = BotApi(self.cloud, self.p_token)
            self.stat_base = 'http://127.0.0.1:%d' % stat_port
            follower = threading.Thread(target=self.follow_logs, daemon=True)
            follower.start()
            self.wait_ready()
            say('the server answers getMe')
            if a.fake_session_count > 1:
                seen = self.state.wait(lambda: self.state.find(0, ('test_count',)), a.ready_timeout_seconds)
                if seen is None:
                    raise SetupError('no TDLIB_TEST_SESSION_COUNT warning in the log: is %s the test image?' %
                                     a.image)
                say('the server acts as if %s main sessions were allowed', seen['m'][0])
            for target in (self.updates_loop, self.observer_loop, self.metrics_loop):
                self.thread(target)
            self.synchronize()
            self.pre_check()
            for target in (self.poster_loop, self.load_loop, self.action_loop):
                self.thread(target)
            say('baseline for %d s', a.settle_seconds)
            self.sleep_until(time.time() + a.settle_seconds)
            if a.fake_session_count <= 1 and self.state.find(0, ('test_count',)):
                raise SetupError('the server acts on TDLIB_TEST_SESSION_COUNT, although the run has no fake count')
            for k in range(1, a.count + 1):
                self.handover(k)
            self.dense_from = float('inf')
            tail = a.tail_seconds
            if self.exports_message_gaps:
                # a missing message is counted 60 s after a later message, so the final metrics must come later
                tail = max(tail, a.message_gap_wait_seconds - (time.time() - self.last_handover_end))
            say('tail for %d s', tail)
            self.events.emit('tail', seconds=round(tail, 3), last_handover_end=round(self.last_handover_end, 6))
            self.sleep_until(time.time() + tail)
        except Abort as e:
            self.events.emit('abort', reason=str(e))
            rc = EXIT_ABORT
        except SetupError as e:
            self.events.emit('setup_error', what=str(e))
            say('SETUP ERROR: %s', e)
            rc = EXIT_USAGE
        except RunFailed as e:
            self.events.emit('run_error', what=str(e))
            say('RUN FAILED: %s', e)
            failed = True
        except KeyboardInterrupt:
            self.events.emit('run_error', what='interrupted')
            say('interrupted')
            rc = EXIT_USAGE
        finally:
            self.stop.set()
            if follower is not None and self.follower_done.is_set():
                # the abort and forbidden-line checks would cover only a part of the log
                self.events.emit('run_error', what='the log of the server ended before the end of the run (docker '
                                                   'logs -f stopped)')
            for t in self.inflight_threads:
                t.join(timeout=5 if rc is not None or failed else a.inflight_timeout_seconds)
            try:
                self.pool.shutdown(wait=False, cancel_futures=True)
            except TypeError:  # Python 3.8
                self.pool.shutdown(wait=False)
            # the end of the run is now: the wait for the last long poll below mustn't move the analysis windows
            t_end = time.time()
            # the end-of-run logOut follows the last request of T: a request after it would log the bot in again
            skip = self.log_out_skip_reason(rc)
            if skip is None:
                skip = self.quiesce()
            if getattr(self, 'stat_base', None):
                values = self.metrics_snapshot()
                if values is not None:
                    self.events.emit('metrics', v=values, final=1)
            self.events.emit('end', t=t_end)
            try:
                self.log_out(skip)
                self.backend.stop()
            finally:
                if follower is not None:
                    follower.join(timeout=90)
                self.backend.cleanup()
        return self.finish(rc)

    # ---------------------------------------------------------------- the end-of-run logOut
    def log_out_skip_reason(self, rc):
        """Why the end-of-run logOut of T is skipped, or None. Each run logs T in with a new volume; logOut ends that
        authorization, so that a run leaves none behind (the Bot API asks to log a bot out of the cloud server before it
        runs locally: https://core.telegram.org/bots/api#logout)."""
        if not self.ready:
            return "the bot under test wasn't logged in (the server didn't answer getMe)"
        if rc == EXIT_ABORT or self.state.abort_reason:
            return 'the run was aborted for safety, and its authorization is probably lost already'
        if getattr(self.backend, 'keep_volume', False):
            return ('--keep-volume keeps the database and the key of the bot under test, so its authorization stays '
                    'valid: when the volume is no longer needed, call logOut through a server on it or revoke the token '
                    'in @BotFather')
        return None

    def quiesce(self):
        """Sends no new request of T and waits until its active ones have returned; returns why logOut is skipped, or
        None. A request that reaches the server after logOut logs the bot in again: the server keeps the logged-out
        client for 1 s only if it was authorized more than 30 min ago (telegram-bot-api/Client.cpp, finish_closing),
        then creates a new one for the next request."""
        with self.t_api.lock:
            self.t_api.closed = True
        deadline = time.time() + self.args.poll_timeout_seconds + 15
        try:
            while self.t_api.active and time.time() < deadline:
                time.sleep(0.05)
        except KeyboardInterrupt:
            return 'interrupted'
        if self.t_api.active:
            return ('%d requests of the bot under test were still active, and one that reaches the server after logOut '
                    'would log the bot in again' % self.t_api.active)
        return None

    def log_out(self, skip):
        """Ends this run's authorization of T with logOut through the local server; an error is reported, never a
        failure of the run. TDLib and the server log 'Logging out' (TD:td/telegram/AuthManager.cpp:948,
        telegram-bot-api/Client.cpp:10249), which aborts a run, so the server's lines from the logOut on go to
        server-logout.log, where only lines that the logOut doesn't cause fail the run (no abort there)."""
        if skip is not None:
            self.events.emit('logout', result='skipped', why=skip)
            say('logOut of the bot under test skipped: %s', skip)
            return
        try:
            # the lines logged before the logOut, which docker logs may still be passing on, go to server.log
            quiet = time.time() + 3.0
            while time.time() < quiet and time.time() - self.last_line_at < 0.5 and not self.follower_done.is_set():
                time.sleep(0.05)
            if self.state.abort_reason:
                skip = 'the run was aborted for safety while it ended, and its authorization is probably lost already'
                self.events.emit('logout', result='skipped', why=skip)
                say('logOut of the bot under test skipped: %s', skip)
                return
            self.logging_out.set()
            r = self.t_api.call('logOut', timeout=60, force=True)
        except KeyboardInterrupt:
            self.events.emit('logout', result='failed', code=0, err='interrupted', lat=0)
            say('logOut of the bot under test FAILED: interrupted')
            return
        self.events.emit('logout', result='ok' if r.ok else 'failed', code=r.code, err=r.err, lat=round(r.lat, 3))
        if r.ok:
            say('logOut of the bot under test: OK in %.1f s; the server\'s log from now on is in server-logout.log, '
                'where only lines that the logOut doesn\'t cause fail the run', r.lat)
        else:
            say('logOut of the bot under test FAILED: %s; reported, not a failure of the run: the authorization of this '
                'run may remain', r.err)

    def finish(self, rc):
        self.events.close()
        log_lines = []
        if os.path.exists(self.log_path):
            with open(self.log_path, encoding='utf-8', errors='replace') as f:
                log_lines = f.read().splitlines()
        logout_lines = None
        if os.path.exists(self.logout_log_path):
            with open(self.logout_log_path, encoding='utf-8', errors='replace') as f:
                logout_lines = f.read().splitlines()
        report = analyze(self.events.lines, log_lines, logout_lines=logout_lines)
        self.report = report
        leaks = scan_secrets(self.out_dir, [self.t_token, self.p_token, self.api_hash, self.stat_token])
        report.criterion('no token, api_hash or statistics token in the artifacts (%d files with one, redacted now)' %
                         len(leaks), not leaks)
        text = report.to_string()
        with open(os.path.join(self.out_dir, 'summary.txt'), 'w', encoding='utf-8') as f:
            f.write(REDACT(text))
        sys.stdout.write('\n' + REDACT(text))
        sys.stdout.write('summary: %s\n' % os.path.join(self.out_dir, 'summary.txt'))
        sys.stdout.flush()
        # an AUTH_KEY_ or Logging out line means: stop all tests, whatever else happened
        if report.aborted or self.state.abort_reason:
            return EXIT_ABORT
        if rc is not None:
            return rc
        return EXIT_PASS if report.passed() else EXIT_FAIL


# ------------------------------------------------------------------------------------------------ analysis
class Report:
    def __init__(self):
        self.lines = []
        self.criteria = []
        self.aborted = False

    def add(self, line):
        self.lines.append(line)

    def criterion(self, text, ok):
        self.criteria.append((text, bool(ok)))

    def passed(self):
        return not self.aborted and all(ok for _, ok in self.criteria)

    def to_string(self):
        out = [line + '\n' for line in self.lines]
        out.append('criteria:\n')
        for text, ok in self.criteria:
            out.append('  %s  %s\n' % ('PASS' if ok else 'FAIL', text))
        out.append('RESULT: %s\n' % ('ABORTED' if self.aborted else 'PASS' if self.passed() else 'FAIL'))
        return ''.join(out)

    def get(self, prefix):
        for text, ok in self.criteria:
            if text.startswith(prefix):
                return ok
        return None


def median(values):
    return statistics.median(values) if values else float('nan')


def fmt(value):
    return 'n/a' if value is None or value != value else '%.3f' % value


def merge_windows(times, gap, before, after):
    windows = []
    for t in sorted(times):
        if windows and t - before <= windows[-1][1]:
            windows[-1][1] = max(windows[-1][1], t + after)
        else:
            windows.append([t - before, t + after])
    return windows


def in_windows(t, windows):
    return any(w[0] <= t <= w[1] for w in windows)


def private_actions(updates, since):
    """The first receive times of the actions of the pre-run check among T's updates from 'since' on: the message m0,
    the button b0, and the chat member updates of a private chat that block (new status kicked) and unblock (old status
    kicked) the bot."""
    found = {}
    for e in updates:
        if e['t'] < since:
            continue
        kind, text, private = e.get('kind'), (e.get('text') or '').strip(), int(e.get('chat') or 0) > 0
        if kind == 'dm' and text == 'm0':
            name = 'm0'
        elif kind == 'cb' and text == 'b0':
            name = 'b0'
        elif kind == 'member' and private and e.get('new') == 'kicked':
            name = 'block'
        elif kind == 'member' and private and e.get('old') == 'kicked':
            name = 'unblock'
        else:
            continue
        found.setdefault(name, e['t'])
    return found


# lines that the end-of-run logOut itself causes (TD:td/telegram/AuthManager.cpp:948, telegram-bot-api/Client.cpp:10249,
# TD:td/mtproto/PingConnection.cpp:171, the closing sessions' AUTH_KEY_ errors)
LOGOUT_LINES = ('Logging out', 'Destroy auth key', 'AUTH_KEY_')


def analyze(events, log_lines, unconfirmed_ok=False, logout_lines=None):
    rep = Report()
    by = collections.defaultdict(list)
    for e in events:
        by[e['ev']].append(e)
    if not by['start']:
        rep.criterion('the events have a start event', False)
        return rep
    st = by['start'][0]
    expect = st['expect']
    count = int(st['count'])
    fake = int(st.get('fake') or 0)
    # with the fake count the server's TDLib uses temporary keys, so the old instance prepares the successor key; a test
    # bot without it has 1 main session and no temporary keys, so the server skips the key step (L8)
    with_key = fake > 1
    bot = str(st['bot'])
    labels = (bot, bot + '_test')
    tag = st.get('tag', '')
    max_key = float(st.get('max_key', 5.0))
    max_cut = float(st.get('max_cut', 0.5))
    max_route = float(st.get('max_route', 5.0))
    t_begin = st['t']
    t_end = by['end'][-1]['t'] if by['end'] else max(e['t'] for e in events)
    rep.add('mode: server-%s, %d restarts requested, fake session count %s, test hooks %s, image %s%s' %
            (expect, count, fake or 'none', st.get('hooks') or 'none', st.get('image', st.get('backend', '?')),
             ' built from commit %s' % st['source_commit'] if st.get('source_commit') else ''))
    for e in by['abort']:
        rep.aborted = True
        rep.add('ABORTED: ' + e.get('reason', ''))
    for e in by['setup_error']:
        rep.add('setup error: ' + e.get('what', ''))
    for e in by['run_error']:
        rep.add('run error: ' + e.get('what', ''))

    # ------------------------------------------------ the server's log
    recs = [r for r in (parse_log_line(line) for line in log_lines) if r is not None]
    forbidden = [r for r in recs if is_forbidden(r['raw'])]
    # also a line logged after the last check of the run, for example during the final snapshot or docker stop
    abort_lines = [r for r in recs if is_abort(r['raw'])]
    if abort_lines and not rep.aborted:
        rep.aborted = True
        rep.add('ABORTED: the server logged: ' + abort_lines[0]['raw'][:300])

    def is_mine(r):
        if r['kind'] in BOT_KINDS:
            return r['bot'] in labels
        if r['kind'] in ('sc_change', 'sc', 'cancel', 'option_error'):  # Client and TDLib lines of the bot
            return get_tag_bot(r['tag']) in labels or r['tag'] == ''
        return r['kind'] == 'test_count'
    mine = [r for r in recs if r['kind'] is not None and is_mine(r)]
    # a line without the TDLib prefix has no time; the windows around the cuts need it
    untimed = [r for r in mine if r['t'] is None]
    mine = [r for r in mine if r['t'] is not None]
    l0_idx = [i for i, r in enumerate(mine) if r['kind'] == 'L0']
    hs = []
    for n, i in enumerate(l0_idx):
        j = l0_idx[n + 1] if n + 1 < len(l0_idx) else len(mine)
        seg = mine[i + 1:j]
        h = {'k': n + 1, 'L0': mine[i], 'seg': seg}
        for kind in ('L7', 'L8', 'L1', 'L2', 'pause', 'L3', 'L4', 'route', 'cold', 'L5', 'L6', 'cancel', 'failed',
                     'sc_change', 'option_error') + UNEXPECTED_KINDS:
            h[kind] = [r for r in seg if r['kind'] == kind]
        first = lambda kind, h=h: h[kind][0] if h[kind] else None  # noqa: E731
        h['first'] = first
        anchor = first('L3') or first('cold')
        h['t_l0'] = mine[i]['t']
        h['t_cut'] = anchor['t'] if anchor else None
        sw = first('L4') or first('cold')
        h['t_switch'] = sw['t'] if sw else None
        # the new instance gets requests after the routing line, else from the switch
        h['t_route'] = first('route')['t'] if first('route') and sw else None
        hs.append(h)
    test_counts = [r for r in mine if r['kind'] == 'test_count']
    sc_values = [int(r['m'][0]) for r in mine if r['kind'] == 'sc']

    # ------------------------------------------------ the container's clock against the host's: the server logs
    # 'Graceful restart ... was requested' while it handles the restart request, whose host times are ts and te
    requested = [r for r in mine if r['kind'] == 'requested' and r['t'] is not None]
    accepted = sorted((e for e in by['trigger'] if e.get('code') == 200 and int(e.get('n') or 0) > 0 and 'ts' in e),
                      key=lambda e: int(e['k']))
    skews = []
    for e, r in zip(accepted, requested):
        skews.append(r['t'] - min(max(r['t'], e['ts']), e['te']))
    max_skew = max((abs(x) for x in skews), default=None)
    if skews:
        rep.add('clock of the container against the host: largest offset %.3f s over %d restart requests' %
                (max_skew, len(skews)))

    # ------------------------------------------------ outages of the test machine: P got no HTTP answer
    outage_times = [e['ts'] for e in by['p_send'] if e.get('code') == 0] + \
                   [e['t'] for e in by['p_obs_err'] if e.get('code') == 0]
    outages = merge_windows(outage_times, 30, 10, 60)
    if outages:
        rep.add('network outages of the test machine (the poster got no answer): ' +
                ', '.join('+%.0f..+%.0f s' % (w[0] - t_begin, w[1] - t_begin) for w in outages))

    # ------------------------------------------------ per handover
    triggers = {}
    for e in by['trigger']:
        if e.get('code') == 200 and int(e.get('n') or 0) > 0:
            triggers.setdefault(int(e['k']), e)
    probes_ok = [e for e in by['req'] if e['kind'] in PROBE_KINDS and e['ok']]
    reqs = by['req']
    exclusion = []
    for h in hs:
        end = h['t_switch'] if h['t_switch'] is not None else h['t_l0'] + 30
        end = max(end, h['t_route'] or end)
        exclusion.append((h['t_l0'] - 3.0, end + 5.0))
    for e in by['trigger']:
        exclusion.append((e['t'] - 3.0, e['t'] + 3.0))
    t_ready = by['ready'][0]['t'] if by['ready'] else t_begin
    baseline_req = [e['lat'] for e in probes_ok
                    if e['ts'] > t_ready + 5 and not any(a <= e['te'] <= b for a, b in exclusion)]
    posts = {}
    for e in by['p_send']:
        if e.get('mid'):
            posts[int(e['mid'])] = e
    deliveries = collections.defaultdict(list)
    foreign = 0
    chat = int(st.get('chat') or 0)
    # a post of the run skipped by T's first getUpdates(offset=-1) is foreign: it is before T's start
    skipped_own = 0
    for e in by['updates_start']:
        if e.get('mid') and int(e.get('chat') or 0) == chat and int(e['mid']) in posts:
            del posts[int(e['mid'])]
            skipped_own += 1
            foreign += 1
    sync_re = re.compile(r'^sync \d+ %s$' % re.escape(tag))
    sync_received = 0
    # posts whose answer P didn't get have no message identifier; their texts '#<n> <tag>' identify them
    unanswered = {'#%d %s' % (int(e['n']), tag): e for e in by['p_send'] if not e.get('mid')}
    unanswered_deliveries = collections.Counter()
    for e in by['upd']:
        if e['kind'] == 'post' and e.get('mid') is not None:
            # message identifiers are per channel
            if int(e.get('chat') or 0) != chat:
                foreign += 1
            elif int(e['mid']) in posts:
                deliveries[int(e['mid'])].append(e)
            elif (e.get('text') or '') in unanswered:
                unanswered_deliveries[e['text']] += 1
            elif sync_re.match(e.get('text') or ''):
                sync_received += 1
            elif not (e.get('text') or '').endswith(' ' + tag) or not (e.get('text') or '').startswith('#'):
                foreign += 1
    post_delay = {}
    for mid, p in posts.items():
        if deliveries[mid]:
            post_delay[mid] = (deliveries[mid][0]['t'] - (p['ts'] + p['lat']), p['ts'] + p['lat'])
    post_excl = [(h['t_l0'] - 3.0, (h['t_switch'] or h['t_l0'] + 30) + 10.0) for h in hs]
    baseline_post = [d for d, ta in post_delay.values() if not any(a <= ta <= b for a, b in post_excl)]
    base_req_median = median(baseline_req)
    base_post_median = median(baseline_post)

    bad = collections.defaultdict(list)
    req_pauses = []
    upd_pauses = []
    thin = []
    for h in hs:
        k = h['k']
        f = h['first']
        line = 'handover %d:' % k
        l1, l2, l7, l8 = f('L1'), h['L2'], f('L7'), h['L8']
        for r in l8:
            line += ' key step skipped: session_count is %s (L8),' % r['m'][1]
        if l1:
            line += ' key %s s (L1),' % l1['m'][1]
        for r in l2:
            line += ' L2 after %s s: %s,' % (r['m'][1], r['m'][2])
        if l7:
            line += ' without hot handover: %s,' % l7['m'][1]
        if f('L3'):
            line += ' cut %s s, %s bytes copied,' % (f('L3')['m'][1], f('L3')['m'][2])
        sw = f('L4') or f('cold')
        if sw:
            line += ' %s %s s after L0 with %s delayed queries,' % ('switched' if f('L4') else 'closed (cold)',
                                                                    sw['m'][1], sw['m'][2])
        if f('L5'):
            m = f('L5')['m']
            line += ' retired instance closed after %s s%s (%s dropped%s, %s forwarded, %s duplicates),' % (
                m[1], ' at the lifetime limit' if m[2] else '', m[3], ': ' + m[4] if m[4] else '', m[5], m[6])
        if f('L6'):
            line += ' L6 %.3f s after L5,' % (f('L6')['t'] - f('L5')['t'] if f('L5') else float('nan'))
        for r in h['cancel'] + h['failed']:
            line += ' CANCELLED: %s,' % r['m'][-1]
        for kind, what in (('old_closed', 'THE NEW INSTANCE WAS CLOSED, the old one closed by the server'),
                           ('recreated', 'THE NEW INSTANCE WAS CREATED AGAIN'), ('restart_stuck', 'RESTART STUCK'),
                           ('slot_error', 'BROKEN DATABASE SLOT')):
            if h[kind]:
                line += ' %s,' % what
        # the mode's lines
        if expect == 'hot' and not with_key:
            # a bot with 1 main session uses no temporary keys, so the server skips the key step at once
            if len(l8) != 1 or l8[0]['m'][1] not in ('0', '1') or l1 is not None or l2 or \
                    l8[0]['t'] - h['t_l0'] > 1.0:
                bad['key'].append(k)
        elif expect == 'hot':
            excused = l2 and all(in_windows(r['t'], outages) for r in l2)
            key_ok = (l1 is not None and float(l1['m'][1]) <= max_key and not l2) or (l1 is None and excused)
            if not key_ok or l8:
                bad['key'].append(k)
        elif expect == 'control':
            if l1 is not None or not l2 or l2[0]['m'][2] != 'disabled' or l8:
                bad['key'].append(k)
        if expect in ('hot', 'control'):
            l3, l4, l5, l6 = f('L3'), f('L4'), f('L5'), f('L6')
            seg = h['seg']
            pos = {id(r): i for i, r in enumerate(seg)}
            if l7 is not None or l3 is None or float(l3['m'][1]) >= max_cut or l4 is None or pos[id(l4)] < pos[id(l3)]:
                bad['cut'].append(k)
            if l5 is None or l5['m'][2] or l6 is None or (l4 is not None and pos[id(l5)] < pos[id(l4)]) or \
                    pos[id(l6)] < pos[id(l5)]:
                bad['close'].append(k)
            # requests go to the old instance until the new one is connected, and it isn't closed before
            route = f('route')
            if len(h['route']) != 1 or l4 is None or pos[id(route)] < pos[id(l4)] or \
                    (l5 is not None and pos[id(l5)] < pos[id(route)]):
                bad['route_line'].append(k)
            if expect == 'hot' and (k in bad['route_line'] or route['m'][2] != 'connected' or
                                    float(route['m'][1]) > max_route):
                bad['route'].append(k)
            if route is not None:
                line += ' requests to the new instance %s s after the switch (%s)' % (route['m'][1], route['m'][2])
                if h['t_switch'] is not None:
                    before = [e['lat'] for e in probes_ok if h['t_switch'] < e['te'] < route['t']]
                    line += ', %d probes answered between them (the server sends them to the old instance), slowest ' \
                            '%s s,' % (len(before), fmt(max(before) if before else None))
                else:
                    line += ','
            if l4 is not None and l6 is not None:
                between = [r for r in h['sc_change'] if pos[id(l4)] < pos[id(r)] < pos[id(l6)]]
                after = [r for r in h['sc_change'] if pos[id(r)] > pos[id(l6)]]
                per_dc = collections.Counter()
                wrong = 0
                for r in after:
                    dc = re.search(r'SessionMultiProxy:(\d+):main', r['actor'])
                    per_dc[dc.group(1) if dc else '?'] += 1
                    target = int(r['m'][1])
                    if int(r['m'][0]) != 1 or (fake > 1 and target != fake - 1) or target < 2:
                        wrong += 1
                if after:
                    line += ' sessions %s after L6,' % ', '.join('%s->%s' % r['m'] for r in after)
                if not with_key:
                    # every instance of a bot with 1 main session keeps 1
                    if between or after:
                        bad['sessions'].append(k)
                elif between or not after or wrong or any(c != 1 for c in per_dc.values()):
                    bad['sessions'].append(k)
            else:
                bad['sessions'].append(k)
        if expect == 'cold':
            # without the option the server makes the usual restart without deciding anything
            if l7 is not None or f('cold') is None:
                bad['cold'].append(k)
            if any(h[kind] for kind in HOT_KINDS):
                bad['hot_lines'].append(k)
        if h['cancel'] or h['failed']:
            bad['cancel'].append(k)
        # pauses and evidence around the cut
        t_cut = h['t_cut']
        if t_cut is not None:
            # the request pause: every probe whose interval overlaps [t_cut - 1, max(t_cut, t_route) + 2], one window
            # from before the cut, through the requests that the old instance answers until the routing line, to the
            # first requests of the new instance in the 2 s after it; a request delayed by the cut is answered only when
            # an instance is ready, which can be after the window
            t_route = h['t_route']
            end = max(t_cut, t_route if t_route is not None else t_cut) + 2.0
            pause_window = [e['lat'] for e in probes_ok if e['ts'] <= end and e['te'] >= t_cut - 1.0]
            # the evidence around the cut: the probes that overlap [t_cut - 1, t_cut + 2]
            window = [e['lat'] for e in probes_ok if e['ts'] <= t_cut + 2.0 and e['te'] >= t_cut - 1.0]
            # the probes active in the 2 s after the routing line, reported apart
            route_window = [e['lat'] for e in probes_ok if t_route is not None and e['ts'] <= t_route + 2.0 and
                            e['te'] >= t_route]
            req_pause = max(pause_window) - base_req_median if window else float('nan')
            win_posts = [d for d, ta in post_delay.values() if h['t_l0'] - 1.0 <= ta <= t_cut + 5.0]
            upd_pause = max(win_posts) - base_post_median if win_posts else float('nan')
            # a cold restart closes the instance only after its active requests, so its cut can come long after the
            # decision line, around which P posts
            lo = h['t_l0'] - 1.0 if expect == 'cold' else t_cut - 1.0
            n_posts = sum(1 for p in posts.values() if lo <= p['ts'] <= t_cut + 5.0)
            req_pauses.append(req_pause)
            upd_pauses.append(upd_pause)
            line += ' request pause %s s%s, update pause %s s, %d posts and %d probes around the cut' % (
                fmt(req_pause), ' (%s s after the routing line)' % fmt(max(route_window) - base_req_median)
                if route_window else '', fmt(upd_pause), n_posts, len(window))
            if n_posts < 3 or len(window) < 10:
                thin.append(k)
        else:
            thin.append(k)
        rep.add(line.rstrip(','))

    # ------------------------------------------------ requests
    # the prompt k=0 is the pre-run check, not a handover: its actions are checked before the first restart request
    prompts = [p for p in by['prompt'] if int(p.get('k') or 0) > 0]
    member_updates = [e for e in by['upd'] if e['kind'] == 'member' and int(e.get('chat') or 0) > 0]
    block_windows = []
    for p in prompts:
        last = max([u['t'] for u in member_updates if p['t'] <= u['t'] <= p['t'] + 600] or [0])
        block_windows.append((p['t'] - 1.0, last + 5.0 if last else p['t'] + 120.0))
    pre_found = {}
    for e in by['pre_check']:
        if e.get('result') != 'skipped':
            since = float(e.get('since') or e['t'])
            pre_found = private_actions(by['upd'], since)
            block_windows.append((since, pre_found['unblock'] + 5.0 if 'unblock' in pre_found else since + 120.0))
    req_errors = []
    blocked = 0
    excused_429 = 0
    for e in reqs:
        if e['ok']:
            continue
        if BLOCKED_TEXT in (e.get('err') or '') and any(a <= e['te'] <= b for a, b in block_windows):
            blocked += 1
            continue
        if e['kind'] == 'action' and str(e.get('code')) == '429' and \
                any(w[0] <= e['te'] <= w[1] + 120 for w in outages):
            excused_429 += 1
            continue
        req_errors.append(e)
    for e in req_errors[:8]:
        rep.add('  request %s failed at +%.3f s: %s' % (e['kind'], e['te'] - t_begin, e.get('err', '')))
    if blocked:
        rep.add('requests refused with USER_IS_BLOCKED while the owner kept the bot blocked after a prompt: %d '
                '(not failures)' % blocked)
    if excused_429:
        rep.add('chat actions refused with 429 right after a network outage: %d (not failures)' % excused_429)

    # ------------------------------------------------ the first requests after each switch (plan section 6)
    first_bad = []
    file_bad = []
    for h in hs:
        if h['t_switch'] is None:
            continue
        t_first = h['t_route'] if h['t_route'] is not None else h['t_switch']
        for kind in ('getChatC', 'getChatU', 'first-msgC'):
            if kind == 'first-msgC':
                # T sends it a few ms after it reads the routing line, and the container's clock may be ahead of the
                # host's by more (the live server-handover of 2026-12-10: 3 of 50 messages started before the log time
                # of their L4, by up to 0.056 s), so it is the message of this handover by its number, not the first
                # one after the log time
                after = sorted((e for e in reqs if e['kind'] == kind and int(e.get('k') or 0) == h['k']),
                               key=lambda e: e['ts'])
            else:
                # the probes are dense: one of each kind every 0.2 s
                after = sorted((e for e in reqs if e['kind'] == kind and e['ts'] >= t_first), key=lambda e: e['ts'])
            if kind == 'getChatU' and not int(st.get('user') or 0):
                continue
            if not after or not after[0]['ok']:
                first_bad.append('%s of handover %d' % (kind, h['k']))
        ops = [e for e in reqs if e['kind'] == 'fileop' and int(e.get('k') or 0) == h['k']]
        if not ops or not ops[0]['ok']:
            file_bad.append(h['k'])
        else:
            rep.add('first file operation after the %s of handover %d: %.3f s' % (
                'routing line' if h['t_route'] is not None else 'switch', h['k'], ops[0]['lat']))

    # ------------------------------------------------ updates
    uids = [e['uid'] for e in by['upd'] if e.get('uid') is not None]
    uid_dups = len(uids) - len(set(uids))
    uid_inv = sum(1 for i in range(1, len(uids)) if uids[i] <= uids[i - 1])
    lost = []
    dups = []
    for mid, p in sorted(posts.items()):
        n = len(deliveries[mid])
        # a post answered less than 10 s before the end may still be on its way
        if n == 0 and p['ts'] + p['lat'] < t_end - 10:
            lost.append(mid)
        elif n > 1:
            dups.append(mid)
    for mid in lost[:10]:
        rep.add('  LOST post #%s (message %d) sent at +%.1f s' % (posts[mid]['n'], mid, posts[mid]['ts'] - t_begin))
    for mid in dups[:10]:
        rep.add('  DUPLICATE post #%s (message %d) delivered %d times' % (posts[mid]['n'], mid, len(deliveries[mid])))
    for text, n in sorted(unanswered_deliveries.items()):
        if n > 1:
            dups.append(text)
            rep.add('  DUPLICATE post %s (the poster got no answer) delivered %d times' % (text.split(' ')[0], n))
    # in the order of delivery: all updates of one getUpdates answer have the same receive time
    order = sorted((d[0]['uid'], mid) for mid, d in deliveries.items() if d)
    inversions = sum(1 for i in range(1, len(order)) if order[i][1] < order[i - 1][1])
    manual = collections.Counter()
    for e in by['upd']:
        if e['kind'] == 'dm':
            manual['dm:%s:%s' % (e['chat'], e['mid'])] += 1
        elif e['kind'] == 'cb':
            manual['cb:%s' % e['qid']] += 1
        elif e['kind'] in ('member', 'chat_member'):
            manual['member:%s:%s:%s:%s' % (e['chat'], e['date'], e['old'], e['new'])] += 1
    manual_bad = sum(1 for v in manual.values() if v != 1)
    missing = []
    for p in prompts:
        k = int(p['k'])
        if not any(e['kind'] == 'dm' and int(e.get('k') or 0) == k for e in by['upd']):
            missing.append('m%d' % k)
        if not any(e['kind'] == 'cb' and int(e.get('k') or 0) == k for e in by['upd']):
            missing.append('b%d' % k)
        if not any(e['t'] >= p['t'] for e in member_updates):
            missing.append('block/unblock %d' % k)

    # ------------------------------------------------ in-flight requests
    observer = not by['p_obs_disabled']
    inflight_mode = st.get('inflight', 'none')
    inflight_bad = 0
    inflight_early = 0
    done = {int(e['k']): e for e in by['inflight_done']}
    for s in by['inflight_start']:
        k = int(s['k'])
        d = done.get(k)
        h = hs[k - 1] if 0 < k <= len(hs) else None
        after_cut = d is not None and h is not None and h['t_cut'] is not None and d['te'] > h['t_cut']
        caption = 'v%d %s' % (k, tag)
        copies = sum(1 for o in by['p_obs'] if o.get('field') == 'channel_post' and o.get('text') == caption)
        if d is None or not d['ok'] or not observer or copies != 1:
            inflight_bad += 1
        elif expect in ('hot', 'control') and not after_cut:
            # it didn't test the in-flight path of plan 11.6 #4: use a slower URL or a bigger upload
            inflight_bad += 1
            inflight_early += 1
        rep.add('in-flight v%d (%s): %s%s, channel copies seen by the poster: %s' % (
            k, s.get('what', ''), 'not completed' if d is None else
            ('sent after %s s' % d['dur'] if d['ok'] else 'FAILED %s' % d.get('err', '')),
            ', after the cut' if after_cut else '', copies if observer else 'not observed'))

    # ------------------------------------------------ T's messages and files in C: exactly one copy each
    copies_bad = []
    copies_checked = 0
    if observer:
        obs_texts = collections.Counter(o.get('text') for o in by['p_obs'] if o.get('field') == 'channel_post')
        for e in reqs:
            # a request answered less than 10 s before the end may not have been observed yet
            if e['kind'] in ('msgC', 'first-msgC', 'fileop') and e['ok'] and e.get('text') and e['te'] < t_end - 10:
                copies_checked += 1
                if obs_texts[e['text']] != 1:
                    copies_bad.append(e)
        for e in copies_bad[:5]:
            rep.add('  %d copies in the channel of %s "%s" answered at +%.3f s' % (obs_texts[e['text']], e['kind'],
                                                                                 e['text'], e['te'] - t_begin))

    # ------------------------------------------------ metrics
    snaps = by['metrics']
    m_first = snaps[0]['v'] if snaps else {}
    m_last = snaps[-1]['v'] if snaps else {}

    def msum(values, name):
        return sum(v for key, v in values.items() if key == name or key.startswith(name + '{'))
    restarts_delta = msum(m_last, 'tgbotapi_bot_tdlib_restarts_total') - \
        msum(m_first, 'tgbotapi_bot_tdlib_restarts_total')
    failed_total = msum(m_last, 'tgbotapi_tdlib_failed_restarts_total')
    in_progress_max = max([msum(s['v'], 'tgbotapi_bot_tdlib_restart_in_progress') for s in snaps] or [0])
    delayed_max = max([msum(s['v'], 'tgbotapi_bot_tdlib_restart_delayed_requests') for s in snaps] or [0])
    uptime_resets = 0
    prev = None
    for s in snaps:
        u = msum(s['v'], 'tgbotapi_bot_instance_uptime_seconds')
        if prev is not None and u < prev:
            uptime_resets += 1
        prev = u
    # messages of private chats and basic groups, which the server didn't receive from TDLib or dropped, are counted 60
    # s after a later message, so a loss in the last minute of the run isn't counted yet
    has_message_gaps = any(key.startswith(MISSING_MESSAGES + '{') for key in m_last)
    missing_messages = msum(m_last, MISSING_MESSAGES) - msum(m_first, MISSING_MESSAGES)
    recovered_messages = msum(m_last, RECOVERED_MESSAGES) - msum(m_first, RECOVERED_MESSAGES)
    missing_by = sorted('%s %g' % (key[len(MISSING_MESSAGES):], value - m_first.get(key, 0))
                        for key, value in m_last.items()
                        if key.startswith(MISSING_MESSAGES + '{') and value - m_first.get(key, 0) > 0)
    # the detector must receive every private message of U and every prompt of T between the first and the last metrics,
    # so that a hook, which stopped passing messages to it, isn't taken for a run without missing messages
    has_checked = any(key == CHECKED_MESSAGES or key.startswith(CHECKED_MESSAGES + '{') for key in m_last)
    checked_messages = msum(m_last, CHECKED_MESSAGES) - msum(m_first, CHECKED_MESSAGES)
    checked_by = sorted('%s %g' % (key[len(CHECKED_MESSAGES):], value - m_first.get(key, 0))
                        for key, value in m_last.items()
                        if key.startswith(CHECKED_MESSAGES + '{') and value - m_first.get(key, 0) > 0)
    has_repeated = any(key.startswith(REPEATED_MESSAGES + '{') for key in m_last)
    repeated_by = sorted('%s %g' % (key[len(REPEATED_MESSAGES):], value - m_first.get(key, 0))
                         for key, value in m_last.items()
                         if key.startswith(REPEATED_MESSAGES + '{') and value - m_first.get(key, 0) > 0)

    def in_checked_window(at):
        return bool(snaps) and snaps[0]['t'] + CHECKED_MARGIN < at <= snaps[-1]['t']
    private_received = len({e['mid'] for e in by['upd'] if e['kind'] == 'dm' and in_checked_window(e['t'])})
    private_sent = sum(1 for e in reqs if e['kind'] == 'prompt-msg' and e['ok'] and in_checked_window(e['te']))
    non200 = sorted('%s %g' % (key, value - m_first.get(key, 0)) for key, value in m_last.items()
                    if key.startswith('tgbotapi_bot_requests_total') and 'code=200' not in key and
                    value - m_first.get(key, 0) > 0)
    rep.add('metrics: restarts +%g, failed restarts %g, restart_in_progress max %g, delayed requests max %g, instance '
            'uptime reset %d times; non-200 answers: %s' % (restarts_delta, failed_total, in_progress_max, delayed_max,
                                                            uptime_resets, '; '.join(non200) or 'none'))
    states = collections.Counter(e['state'] for e in by['state'])
    if states:
        rep.add('statistics page tdlib_restart_state seen: ' + ', '.join('%s %d' % kv for kv in sorted(states.items())))
    if sc_values:
        rep.add('main sessions of the bot ([session_count:N]): %s' % ', '.join(str(v) for v in sc_values[-6:]))
    if expect in ('hot', 'control'):
        routes = [h['first']('route') for h in hs if h['first']('route')]
        times = sorted(float(r['m'][1]) for r in routes)
        rep.add('requests to the new instance: %d of %d handovers when it was connected, %d at the timeout, %d without '
                'the routing line; after the switch p50 %s s, max %s s' % (
                    sum(1 for r in routes if r['m'][2] == 'connected'), len(hs),
                    sum(1 for r in routes if r['m'][2] == 'timeout'), len(hs) - len(routes),
                    fmt(median(times)), fmt(times[-1] if times else None)))
    for e in by['updates_start']:
        rep.add('start: the first getUpdates of the bot under test returned %d update(s) before the run%s' % (
            int(e.get('skipped') or 0), ', among them a post of this run, which is counted as foreign' if skipped_own
            else ''))
    for e in by['synced']:
        rep.add('start: the poster sent %d sync post(s) until the bot under test received one, %s s after the start '
                'of its getUpdates (%d received in all, not counted as posts)' % (int(e.get('n') or 0), e.get('after'),
                                                                                  sync_received))
    for e in by['pre_check']:
        if e.get('result') == 'skipped':
            rep.add('start: pre-run check of private updates (k=0, not a handover): skipped (--no-pre-check)')
            continue
        now = min([p['t'] for p in by['prompt'] if int(p.get('k') or 0) == 0] or [e['t']])
        rep.add('start: pre-run check of private updates (k=0, not a handover): %s%s' % (
            ', '.join('%s %s' % (name, '%+.1f s after NOW' % (pre_found[name] - now) if name in pre_found else
                                 'MISSING') for name in PRE_CHECK_ACTIONS),
            '' if e.get('result') == 'passed' else '; the run stopped before the first restart'))
    for e in by['logout']:
        if e.get('result') == 'ok':
            rep.add('end: logOut of the bot under test through the local server: OK in %s s, so this run leaves no '
                    'authorization of the bot; the server\'s log from then on is in server-logout.log' %
                    e.get('lat'))
        elif e.get('result') == 'failed':
            rep.add('end: logOut of the bot under test FAILED (%s): reported, not a criterion; the authorization of this '
                    'run may remain' % e.get('err', ''))
        else:
            rep.add('end: logOut of the bot under test skipped: %s' % e.get('why', ''))
    rep.add('posts: sent %d, lost %d, duplicates %d, order inversions %d; ignored %d posts not sent by the poster in '
            'this run' % (len(posts), len(lost), len(dups), inversions, foreign))
    rep.add('post latency after the poster\'s answer: baseline median %s s; request latency: baseline median %s s' %
            (fmt(base_post_median), fmt(base_req_median)))
    if forbidden:
        for r in forbidden[:5]:
            rep.add('  FORBIDDEN: ' + r['raw'][:300])

    # ------------------------------------------------ criteria
    n_l0 = len(hs)
    if expect == 'hot' and count < 50:
        rep.add('note: plan 11.7 A1 needs at least 50 handovers; this run requested %d' % count)
    rep.criterion('every requested restart started (L0 %d, accepted requests %d, requested %d)' %
                  (n_l0, len(triggers), count), n_l0 == count and len(triggers) == count)
    if expect == 'hot' and not with_key:
        rep.criterion("every handover skipped the key step at once: one L8 'session_count is 0' or '1' within 1 s after "
                      "L0, no L1 or L2 (%d bad: %s)" % (len(bad['key']), bad['key'] or 'none'), not bad['key'])
    elif expect == 'hot':
        rep.criterion('every handover prepared the successor key (L1) in <= %g s (%d bad: %s)' %
                      (max_key, len(bad['key']), bad['key'] or 'none'), not bad['key'])
    elif expect == 'control':
        rep.criterion("every handover ran without the successor key: L2 'disabled' (%d bad: %s)" %
                      (len(bad['key']), bad['key'] or 'none'), not bad['key'])
    if expect in ('hot', 'control'):
        rep.criterion('every cut took < %g s (L3) and L4 followed (%d bad: %s)' %
                      (max_cut, len(bad['cut']), bad['cut'] or 'none'), not bad['cut'])
        rep.criterion('every retired instance closed without the lifetime limit (L5), then L6 (%d bad: %s)' %
                      (len(bad['close']), bad['close'] or 'none'), not bad['close'])
        if with_key:
            rep.criterion("one 'Change session_count from 1 to %s' per DC after every L6, none between L4 and L6 (%d "
                          "bad: %s)" % (fake - 1 if fake > 1 else 'N-1', len(bad['sessions']), bad['sessions'] or
                                        'none'), not bad['sessions'])
        else:
            rep.criterion("no 'Change session_count' line after L4: every instance of a bot with 1 main session keeps "
                          "1 (%d bad: %s)" % (len(bad['sessions']), bad['sessions'] or 'none'), not bad['sessions'])
        if expect == 'hot':
            rep.criterion('requests went to the new instance because it was connected, at most %g s after the switch '
                          "(one routing line '... connected' after L4 and before L5; %d bad: %s)" %
                          (max_route, len(bad['route']), bad['route'] or 'none'), not bad['route'])
        else:
            rep.criterion('requests went to the new instance after every switch (one routing line after L4 and before '
                          'L5; %d bad: %s)' % (len(bad['route_line']), bad['route_line'] or 'none'),
                          not bad['route_line'])
        if with_key:
            rep.criterion('the server acts on TDLIB_TEST_SESSION_COUNT=%d (warning lines: %d)' %
                          (fake, len(test_counts)), bool(test_counts) and int(test_counts[0]['m'][0]) == fake)
        else:
            rep.criterion('the server ignores TDLIB_TEST_SESSION_COUNT (warning lines: %d)' % len(test_counts),
                          not test_counts)
    if expect == 'cold':
        rep.criterion("every restart was a usual one of the server without the option: 'Closed TDLib instance' and no "
                      "decision line L7 (%d bad: %s)" % (len(bad['cold']), bad['cold'] or 'none'), not bad['cold'])
        rep.criterion('no hot handover line L1-L6, L8 or routing line (%d restarts with one)' % len(bad['hot_lines']),
                      not bad['hot_lines'] and not any(r['kind'] in HOT_KINDS for r in mine))
        rep.criterion('the server ignores TDLIB_TEST_SESSION_COUNT (warning lines: %d)' % len(test_counts),
                      not test_counts)
    rep.criterion('no cancelled or failed restart (%d)' % len(bad['cancel']), not bad['cancel'])
    unexpected = [r for r in mine if r['kind'] in UNEXPECTED_KINDS]
    for r in unexpected[:5]:
        rep.add('  UNEXPECTED: ' + r['text'][:300])
    rep.criterion('no line about a closed new instance, a broken database slot, a recreated new instance, a stuck '
                  'restart or a failed option of hot handovers (%d)' % len(unexpected), not unexpected)
    rep.criterion('metrics: the restarts of the bot increased by %d (+%g), failed restarts %g' %
                  (count, restarts_delta, failed_total), bool(snaps) and restarts_delta == count and failed_total == 0)
    if has_message_gaps:
        rep.criterion('no message of private chats and basic groups was missing in the metrics of the server (missing '
                      '%g: %s; recovered later %g; the run waits --message-gap-wait-seconds after the last handover, '
                      'so that its losses are counted)' %
                      (missing_messages, ', '.join(missing_by) or 'none', recovered_messages),
                      missing_messages == 0)
        rep.criterion('the detector of missing messages received the private messages of the run (checked %s, at '
                      'least %d expected: %d received from U, %d prompts sent by T)' %
                      ('%g' % checked_messages if has_checked else 'not exported', private_received + private_sent,
                       private_received, private_sent),
                      has_checked and checked_messages >= private_received + private_sent)
        if checked_by:
            rep.add('metrics: the messages checked by the detector by source: %s' % ', '.join(checked_by))
        if has_repeated:
            rep.add('metrics: the messages received again by phase (in the overlap mostly the copies of the second '
                    'instance; in the normal phase repeated updates of TDLib): %s' % (', '.join(repeated_by) or 'none'))
    else:
        rep.add('metrics: the server exports no %s, so missing messages of private chats and basic groups aren\'t '
                'checked (a version without the detector)' % MISSING_MESSAGES)
    rep.criterion('every post exactly once (lost %d, duplicates %d)' % (len(lost), len(dups)), not lost and not dups)
    rep.criterion('posts in order (inversions %d)' % inversions, inversions == 0)
    rep.criterion('every update_id once and increasing (%d updates, %d duplicates, %d inversions)' %
                  (len(uids), uid_dups, uid_inv), uid_dups == 0 and uid_inv == 0)
    rep.criterion('every manual message, button and chat member update exactly once (%d keys, %d bad)' %
                  (len(manual), manual_bad), manual_bad == 0)
    rep.criterion('every prompted manual action was received (missing: %s)' % (', '.join(missing) or 'none'),
                  not missing or unconfirmed_ok)
    inflight_missing = inflight_mode != 'none' and len(by['inflight_start']) != count
    rep.criterion('every in-flight request completed once%s, with one copy in the channel (%d of %d restarts, %d bad'
                  '%s%s)' % (', after the cut' if expect in ('hot', 'control') else '', len(by['inflight_start']),
                             count, inflight_bad,
                             ', %d finished before the cut' % inflight_early if inflight_early else '',
                             '' if observer else ', the observer was disabled'),
                  inflight_bad == 0 and not inflight_missing)
    rep.criterion('every message and file that T sent to the channel has exactly one copy in it (%d checked, %d bad%s)'
                  % (copies_checked, len(copies_bad), '' if observer else ', the observer was disabled'),
                  not copies_bad)
    rep.criterion('no request failed (%d)' % len(req_errors), not req_errors)
    if accepted:
        rep.criterion('the clock of the container agrees with the host within 0.25 s, since the windows around the '
                      'cuts are placed by the server\'s log times (largest offset %s s, %d of %d requests matched)' %
                      (fmt(max_skew), len(skews), len(accepted)),
                      len(skews) == len(accepted) and max_skew <= 0.25)
    req_pause = max([p for p in req_pauses if p == p] or [float('nan')])
    upd_pause = max([p for p in upd_pauses if p == p] or [float('nan')])
    if expect == 'hot':
        rep.criterion('request pause <= 1.0 s (%s s above the baseline median)' % fmt(req_pause),
                      req_pause == req_pause and req_pause <= 1.0)
        rep.criterion('update pause <= 1.0 s (%s s above the baseline median, from the poster\'s answer)' %
                      fmt(upd_pause), upd_pause == upd_pause and upd_pause <= 1.0)
    else:
        rep.add('%s run: request pause %s s and update pause %s s above the baseline medians, reported, not checked' %
                (expect, fmt(req_pause), fmt(upd_pause)))
    rep.criterion('every restart has at least 3 posts and 10 probes around its cut (%d without: %s)' %
                  (len(thin), thin or 'none'), not thin and hs)
    rep.criterion('the first getChat(C), getChat(U) and message to C of the new instance (after the routing line) '
                  'succeeded after every switch (bad: %s)' % (', '.join(first_bad) or 'none'), not first_bad and hs)
    rep.criterion('the first file operation of the new instance (after the routing line) succeeded after every switch '
                  '(bad: %s)' % (file_bad or 'none'), not file_bad and hs)
    if logout_lines is not None:
        unexpected = []
        for r in (parse_log_line(line) for line in logout_lines):
            if r is None:
                continue
            other = [s for s in is_forbidden(r['raw']) if s not in LOGOUT_LINES]
            if other or r['kind'] in UNEXPECTED_KINDS:
                unexpected.append(r)
        for r in unexpected[:5]:
            rep.add('  during the end-of-run logOut and stop: ' + r['raw'][:300])
        rep.criterion('no unexpected line during the end-of-run logOut and stop (%d; the lines of the logOut itself '
                      'are expected)' % len(unexpected), not unexpected)
    rep.criterion('no forbidden log line: AUTH_KEY_, Logging out, Destroy auth key, ... (%d)' % len(forbidden),
                  not forbidden)
    if untimed:
        for r in untimed[:3]:
            rep.add('  WITHOUT A TIME: ' + r['raw'][:300])
        rep.criterion('every log line of the server about the bot has the TDLib prefix with a time (%d without)' %
                      len(untimed), False)
    rep.criterion('the run completed (%s)' % ('; '.join(e['what'] for e in by['run_error'] + by['setup_error'])
                                              or 'no error'), not by['run_error'] and not by['setup_error'])
    return rep


# ------------------------------------------------------------------------------------------------ the mock server
# updates_live: after the first request (the login) posts are delivered to T only after this time, as TDLib gets its
# update state only when its main session is connected; connect, own_key: the new instance is connected after the
# switch with the prepared key, or with its own; route_timeout: requests go to it then anyway (1 s with the fault
# route_timeout, as with the server's test hook successor_connect_timeout_seconds); pre_check: U acts on the prompt of
# the pre-run check this long after T's button message, after its NOW line in the dry runs (--prompt-lead-seconds 2 and
# --now-delay-seconds 0.3)
MOCK_TIMINGS = {'key': 0.3, 'cut': 0.1, 'connect': 0.2, 'own_key': 0.6, 'route_timeout': 5.0, 'cold': 0.5,
                'inflight': 3.0, 'update_delay': 0.05, 'user': (0.4, 0.8, 1.2, 2.0), 'retired_lifetime': 60.0,
                'updates_live': 1.5, 'pre_check': 2.5}


def parse_body(headers, body):
    ctype = headers.get('Content-Type') or ''
    params = {}
    if ctype.startswith('application/x-www-form-urlencoded'):
        params.update({k: v[-1] for k, v in urllib.parse.parse_qs(body.decode('utf-8', 'replace')).items()})
    elif ctype.startswith('application/json') and body:
        params.update(json.loads(body.decode('utf-8')))
    elif ctype.startswith('multipart/form-data'):
        boundary = ctype.split('boundary=', 1)[1].strip().encode()
        for part in body.split(b'--' + boundary):
            head, _, value = part.partition(b'\r\n\r\n')
            m = re.search(rb'name="([^"]+)"', head)
            if m is None:
                continue
            if b'filename=' in head:
                params[m.group(1).decode()] = '<file of %d bytes>' % max(0, len(value) - 2)
            else:
                params[m.group(1).decode()] = value[:-2].decode('utf-8', 'replace')
    return params


class MockServer:
    """Imitates the patched server for one bot: the Bot API of T, the statistics port with restarts and metrics, the
    log lines of the patch, the cloud Bot API of P, and the owner U, who acts at every restart after a prompt."""

    def __init__(self, env, log_sink, http_port=0, stat_port=0, cloud_port=0, fault='', timings=None):
        self.env = env
        self.log_sink = log_sink
        self.fault = fault
        self.tm = dict(MOCK_TIMINGS)
        if fault == 'route_timeout':
            self.tm.update(route_timeout=1.0, connect=1.3, own_key=1.3)
        self.tm.update(timings or {})
        self.action_times = {}
        self.stat_token = env.get('TELEGRAM_HTTP_STAT_TOKEN', '')
        try:
            self.fake = int(env.get('TDLIB_TEST_SESSION_COUNT', '0'))
        except ValueError:
            self.fake = 0
        self.key_disabled = 'successor_key_timeout_seconds=0' in env.get('TELEGRAM_BOT_API_TEST_HOOKS', '').replace(
            ' ', '')
        self.hot_flag = env.get('TELEGRAM_TDLIB_RESTART_HOT_HANDOVER') == 'true'
        self.cond = threading.Condition()
        self.token = None
        self.bot_id = None
        self.updates = []
        self.next_uid = 7000
        self.p_updates = []
        self.p_next_uid = 900
        self.channel_mid = 300
        self.user_mid = 40
        self.checked_messages = 0  # private messages, which the detector of missing messages received
        self.state = 'none'
        self.held = []
        self.active = set()
        self.active_n = 0
        self.blocked = False
        self.prompts = []
        self.handover_no = 0
        self.restarts = 0
        self.delayed = 0
        self.requests = collections.Counter()
        self.instance_start = time.time()
        self.live_at = None
        self.servers = []
        self.ports = (http_port, stat_port, cloud_port)
        self.closed = False
        # the time of T's logOut, and T's requests after it, each of which would log the real server in again
        self.logged_out = None
        self.after_logout = 0

    # ---------------------------------------------------------------- log
    def log(self, file, line, actor, text, tag=None, level=2):
        prefix = '[%2d][t%2d][%.9f][%s:%d]' % (level, 3, time.time(), file, line)
        if tag:
            prefix += '[#%s.%d]' % (tag, self.restarts + 1)  # the bot and the number of its TDLib instance
        if actor:
            prefix += '[!%s]' % actor
        # between the color codes of its level, as TDLib writes to stderr
        color = LOG_COLORS.get(level, '')
        self.log_sink(color + prefix + '\t' + text + ('\x1b[0m' if color else ''))

    def log_client(self, line, text):
        self.log('Client.cpp', line, 'Client/%s' % self.token, text, tag=self.bot_id)

    def log_cm(self, line, text):
        self.log('ClientManager.cpp', line, 'ClientManager', text)

    # ---------------------------------------------------------------- lifecycle
    def start(self):
        for kind, port in zip(('local', 'stat', 'cloud'), self.ports):
            server = socketserver.ThreadingTCPServer(('127.0.0.1', port), self.make_handler(kind),
                                                     bind_and_activate=False)
            server.allow_reuse_address = True
            server.daemon_threads = True
            server.server_bind()
            server.server_activate()
            threading.Thread(target=server.serve_forever, kwargs={'poll_interval': 0.1}, daemon=True).start()
            self.servers.append(server)
        self.http_port, self.stat_port, self.cloud_port = (s.server_address[1] for s in self.servers)
        self.log('telegram-bot-api.cpp', 520, '', 'Bot API mock started, hot handover %s' % self.hot_flag)

    def shutdown(self):
        with self.cond:
            self.closed = True
            self.cond.notify_all()
        self.log('ClientManager.cpp', 900, 'ClientManager', 'Stop ClientManager', level=2)
        for server in self.servers:
            server.shutdown()
            server.server_close()

    def make_handler(self, kind):
        mock = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'

            def log_message(self, *args):
                pass

            def do_GET(self):
                self.handle_any()

            def do_POST(self):
                self.handle_any()

            def handle_any(self):
                length = int(self.headers.get('Content-Length') or 0)
                body = self.rfile.read(length) if length else b''
                try:
                    code, ctype, payload = mock.dispatch(kind, self.path, self.headers, body)
                except Exception as e:  # noqa: BLE001 - the mock answers 500 on its own errors
                    code, ctype, payload = 500, 'text/plain', ('mock error %r' % e).encode()
                self.send_response(code)
                self.send_header('Content-Type', ctype)
                self.send_header('Content-Length', str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)
        return Handler

    @staticmethod
    def answer(code, result=None, description=None):
        if code == 200:
            data = {'ok': True, 'result': result}
        else:
            data = {'ok': False, 'error_code': code, 'description': description}
        return code, 'application/json', json.dumps(data).encode()

    def dispatch(self, kind, path, headers, body):
        url = urllib.parse.urlsplit(path)
        params = {k: v[-1] for k, v in urllib.parse.parse_qs(url.query).items()}
        if kind == 'stat':
            return self.stat(url.path, params, headers)
        params.update(parse_body(headers, body))
        m = re.match(r'^/bot([^/]+)/(\w+)$', url.path)
        if m is None or not TOKEN_FULL_RE.match(m.group(1)):
            return self.answer(404, description='Not Found')
        token, method = m.group(1), m.group(2)
        if kind == 'cloud':
            return self.cloud(method, params)
        with self.cond:
            if self.token is None:
                self.token = token
                self.bot_id = token.split(':')[0]
                threading.Thread(target=self.authorized, daemon=True).start()
            elif token != self.token:
                return self.answer(401, description='Unauthorized')
            after_logout = self.logged_out is not None
            if after_logout:
                self.after_logout += 1
        if after_logout:
            self.log('ClientManager.cpp', 100, 'ClientManager', 'mock: %s after logOut: the server would log the bot '
                     'in again' % method)
        code, ctype, payload = self.local(method, params)
        self.requests[(method.lower(), code)] += 1
        return code, ctype, payload

    def authorized(self):
        with self.cond:
            self.live_at = time.time() + self.tm['updates_live']
        self.log('SessionMultiProxy.cpp', 157, 'SessionMultiProxy:2:main', '[session_count:1]', tag=self.bot_id)
        time.sleep(0.2)
        if self.fake > 1:
            self.log('ConfigManager.cpp', 1181, 'ConfigManager',
                     'TDLIB_TEST_SESSION_COUNT=%d: acting as if the server allowed %d main sessions' %
                     (self.fake, self.fake), tag=self.bot_id)
            if self.hot_flag:
                self.log('SessionMultiProxy.cpp', 100, 'SessionMultiProxy:2:main',
                         'Change session_count from 1 to %d' % (self.fake - 1), tag=self.bot_id)
                self.log('SessionMultiProxy.cpp', 157, 'SessionMultiProxy:2:main',
                         '[session_count:%d]' % (self.fake - 1), tag=self.bot_id)

    # ---------------------------------------------------------------- updates
    def deliver(self, update):
        with self.cond:
            if self.live_at is None or time.time() < self.live_at:
                return  # a new login: TDLib doesn't deliver what was posted before it got its update state
            if self.state in ('cut', 'closing', 'connecting'):
                self.held.append(update)  # the new instance delivers them when it is connected
                return
            self.push(update)

    def push(self, update):
        update['update_id'] = self.next_uid
        self.next_uid += 1
        self.updates.append(update)
        self.cond.notify_all()

    def release(self):
        with self.cond:
            self.state = 'none'
            held, self.held = self.held, []
            for update in held:
                self.push(update)
            if self.fault == 'duplicate' and self.handover_no == 2:
                posts = [u for u in self.updates if 'channel_post' in u]
                if posts:
                    self.push(json.loads(json.dumps({'channel_post': posts[-1]['channel_post']})))
            self.cond.notify_all()

    def gate(self):
        # requests wait during the cut and a cold restart; after the switch the old instance answers them at once
        with self.cond:
            if self.state in ('cut', 'closing'):
                self.delayed += 1
                while self.state in ('cut', 'closing') and not self.closed:
                    self.cond.wait(0.05)
                self.delayed -= 1

    def channel_post_for_p(self, mid, chat_id, text):
        with self.cond:
            self.p_updates.append({'update_id': self.p_next_uid, 'channel_post': {
                'message_id': mid, 'chat': {'id': chat_id, 'type': 'channel'}, 'date': int(time.time()),
                'caption' if text.startswith('v') or text.startswith('f') else 'text': text}})
            self.p_next_uid += 1
            self.cond.notify_all()

    # ---------------------------------------------------------------- the local Bot API of T
    def local(self, method, params):
        flood = False
        if method == 'sendChatAction':
            # a flood limit: the test sends at most one chat action per second to a chat (on arrival, before a restart
            # holds it)
            with self.cond:
                now, chat = time.time(), int(params.get('chat_id') or 0)
                flood = now - self.action_times.get(chat, 0.0) < 0.9
                self.action_times[chat] = now
        self.gate()
        if method == 'getUpdates':
            return self.get_updates(params, self.updates, False)
        time.sleep(0.003)
        chat_id = int(params.get('chat_id') or 0)
        if method == 'getMe':
            return self.answer(200, {'id': int(self.bot_id), 'is_bot': True, 'first_name': 'T', 'username': 'mock_bot'})
        if method == 'getChat':
            return self.answer(200, {'id': chat_id, 'type': 'channel' if chat_id < 0 else 'private'})
        if method == 'sendChatAction':
            if chat_id > 0 and self.blocked:
                return self.answer(403, description='Forbidden: ' + BLOCKED_TEXT)
            if flood:
                return self.answer(429, description='Too Many Requests: retry after 2')
            return self.answer(200, True)
        if method == 'answerCallbackQuery':
            return self.answer(200, True)
        if method.lower() == 'logout':
            # the lines of TDLib and of the server
            self.log('AuthManager.cpp', 948, 'AuthManager', 'Logging out by user request', tag=self.bot_id)
            self.log_client(10249, 'Logging out')
            with self.cond:
                self.logged_out = time.time()
            self.log_client(10769, 'Closed')
            return self.answer(200, True)
        if method in ('sendMessage', 'sendDocument', 'sendVideo'):
            text = params.get('text') or params.get('caption') or ''
            if method != 'sendMessage':
                with self.cond:
                    self.active_n += 1
                    rid = self.active_n
                    self.active.add(rid)
                try:
                    time.sleep(self.tm['inflight'] if text.startswith('v') else 0.1)
                finally:
                    with self.cond:
                        self.active.discard(rid)
                        self.cond.notify_all()
            if chat_id > 0:
                if self.blocked:
                    return self.answer(403, description='Forbidden: ' + BLOCKED_TEXT)
                markup = params.get('reply_markup') or ''
                k = re.search(r'"callback_data": ?"b(\d+)"', markup)
                if k and int(k.group(1)) == 0:
                    # the pre-run check: U acts on its NOW line, which no restart precedes
                    threading.Timer(self.tm['pre_check'], self.user_acts, args=(0,)).start()
                elif k:
                    with self.cond:
                        self.prompts.append(int(k.group(1)))
                with self.cond:
                    self.user_mid += 1
                    mid = self.user_mid
                    self.checked_messages += 1
                return self.answer(200, {'message_id': mid, 'chat': {'id': chat_id, 'type': 'private'}, 'text': text})
            with self.cond:
                self.channel_mid += 1
                mid = self.channel_mid
            self.channel_post_for_p(mid, chat_id, text)
            return self.answer(200, {'message_id': mid, 'chat': {'id': chat_id, 'type': 'channel'}})
        return self.answer(404, description='Not Found: method not found')

    def get_updates(self, params, store, is_p):
        offset = int(params.get('offset') or 0)
        timeout = float(params.get('timeout') or 0)
        deadline = time.time() + timeout
        with self.cond:
            while True:
                if offset < 0:
                    result = store[offset:]
                else:
                    result = [u for u in store if u['update_id'] >= offset]
                if result or time.time() >= deadline or self.closed:
                    return self.answer(200, result[:100])
                self.cond.wait(min(0.2, max(0.01, deadline - time.time())))

    # ---------------------------------------------------------------- the cloud Bot API of P
    def cloud(self, method, params):
        if method == 'getUpdates':
            return self.get_updates(params, self.p_updates, True)
        if method == 'sendMessage':
            chat_id = int(params.get('chat_id') or 0)
            with self.cond:
                self.channel_mid += 1
                mid = self.channel_mid
                lost = self.fault == 'lost' and self.handover_no == 2 and self.state != 'none'
            update = {'channel_post': {'message_id': mid, 'chat': {'id': chat_id, 'type': 'channel'},
                                       'date': int(time.time()), 'text': params.get('text', '')}}
            if not lost:
                threading.Timer(self.tm['update_delay'], self.deliver, args=(update,)).start()
            time.sleep(0.02)
            return self.answer(200, {'message_id': mid, 'chat': {'id': chat_id, 'type': 'channel'}})
        return self.answer(404, description='Not Found: method not found')

    # ---------------------------------------------------------------- the statistics port
    def stat(self, path, params, headers):
        if not self.stat_token:
            return 403, 'text/plain', b'Forbidden: access is disabled, because the access token isn\'t set'
        if headers.get('Authorization') != 'Bearer ' + self.stat_token:
            return 401, 'text/plain', b'Unauthorized: the header "Authorization: Bearer <token>" is required'
        if path == '/metrics':
            return 200, 'text/plain; version=0.0.4; charset=utf-8', self.metrics().encode()
        out = []
        restart = params.get('restart')
        if restart:
            n = 0
            with self.cond:
                if self.bot_id is not None and restart in ('all', self.bot_id) and self.state == 'none':
                    self.state = 'preparing'
                    n = 1
            if n:
                self.log_cm(298, 'Graceful restart of TDLib instance of bot %s was requested' % self.bot_id)
                threading.Thread(target=self.restart, daemon=True).start()
            out.append('tdlib_restart_requested\t%d' % n)
        out.append('uptime\t1')
        out.append('tdlib_restart_count\t%d' % self.restarts)
        if self.token:
            out += ['', 'id\t%s' % self.bot_id, 'token\t%s' % self.token, 'username\tmock_bot']
            shown = {'preparing': 'preparing', 'pausing': 'pausing', 'cut': 'draining',
                     'closing': 'closing'}.get(self.state)
            if shown:
                out.append('tdlib_restart_state\t%s' % shown)
                out.append('tdlib_restart_delayed_query_count\t%d' % self.delayed)
        return 200, 'text/plain', ('\n'.join(out) + '\n').encode()

    def metrics(self):
        bot = self.bot_id or '0'
        lines = ['tgbotapi_tdlib_restarts_total %d' % self.restarts, 'tgbotapi_tdlib_failed_restarts_total 0',
                 'tgbotapi_bot_tdlib_restarts_total{bot="%s"} %d' % (bot, self.restarts),
                 'tgbotapi_bot_tdlib_restart_in_progress{bot="%s"} %d' % (bot, self.state not in ('none',
                                                                                    'connecting')),
                 'tgbotapi_bot_tdlib_restart_delayed_requests{bot="%s"} %d' % (bot, self.delayed),
                 'tgbotapi_bot_instance_uptime_seconds{bot="%s"} %.3f' % (bot, time.time() - self.instance_start)]
        for (method, code), n in sorted(self.requests.items()):
            lines.append('tgbotapi_bot_requests_total{bot="%s",method="%s",code="%d",reason=""} %d' %
                         (bot, method, code, n))
        for source in CHECKED_SOURCES:
            lines.append('%s{source="%s"} %d' % (CHECKED_MESSAGES, source,
                                                 self.checked_messages if source == 'new_incoming' else 0))
        for phase in ('normal', 'overlap', 'restart'):
            lines.append('%s{phase="%s"} 0' % (REPEATED_MESSAGES, phase))
        for name in (MISSING_MESSAGES, RECOVERED_MESSAGES):
            for phase, cause in MESSAGE_GAP_LABELS:
                lines.append('%s{phase="%s",cause="%s"} 0' % (name, phase, cause))
        return '\n'.join(lines) + '\n'

    # ---------------------------------------------------------------- a restart
    def user_acts(self, k):
        if self.fault == 'no_private':
            return  # the bot's authorization gets the channel posts, but no private update
        user = 0
        bot_user = {'id': int(self.bot_id), 'is_bot': True, 'first_name': 'T'}
        with self.cond:
            self.user_mid += 1
            mid = self.user_mid
        user = 555000111
        times = self.tm['user']
        sender = {'id': user, 'is_bot': False, 'first_name': 'U'}
        chat = {'id': user, 'type': 'private'}

        def member(old, new, blocked):
            with self.cond:
                self.blocked = blocked
            self.deliver({'my_chat_member': {'chat': chat, 'from': sender, 'date': int(time.time()),
                                             'old_chat_member': {'user': bot_user, 'status': old},
                                             'new_chat_member': {'user': bot_user, 'status': new}}})
        def message():
            with self.cond:
                self.checked_messages += 1
            self.deliver({'message': {'message_id': mid, 'from': sender, 'chat': chat, 'date': int(time.time()),
                                      'text': 'm%d' % k}})
        threading.Timer(times[0], message).start()
        threading.Timer(times[1], self.deliver, args=({'callback_query': {
            'id': str(random.randint(10 ** 12, 10 ** 13)), 'from': sender, 'chat_instance': '1',
            'data': 'b%d' % k}},)).start()
        threading.Timer(times[2], member, args=('member', 'kicked', True)).start()
        threading.Timer(times[3], member, args=('kicked', 'member', False)).start()

    def restart(self):
        self.handover_no += 1
        h = self.handover_no
        t0 = time.time()
        bot = self.bot_id
        self.log_cm(421, 'Start graceful restart of TDLib instance of bot %s with uptime %f because of request' %
                    (bot, t0 - self.instance_start))
        with self.cond:
            prompts, self.prompts = self.prompts, []
        for k in prompts:
            self.user_acts(k)
        if self.fault == 'auth' and h == 2:
            self.log('Session.cpp', 1234, 'Session:2:main', 'Receive error AUTH_KEY_UNREGISTERED', tag=bot, level=1)
        if not self.hot_flag:
            return self.cold_restart(t0)
        if self.fake < 2:
            # a bot with 1 main session uses no temporary keys
            self.log_client(8729, 'Skip temporary key for the next TDLib instance of bot %s: session_count is 0' % bot)
        elif self.key_disabled:
            self.log_client(8745, 'Failed to prepare temporary key for the next TDLib instance of bot %s in %f '
                                  'seconds: disabled' % (bot, time.time() - t0))
        else:
            time.sleep(self.tm['key'])
            self.log_client(8741, 'Prepared temporary key for the next TDLib instance of bot %s in %f seconds' %
                            (bot, time.time() - t0))
        self.log_client(8764, 'Start graceful restart of TDLib instance after 100 updates received in %f seconds' %
                        (time.time() - self.instance_start))
        with self.cond:
            self.state = 'cut'
        t_cut = time.time()
        time.sleep(self.tm['cut'])
        with self.cond:
            old = set(self.active)
            delayed = self.delayed
        self.log_client(9110, 'Hand over bot %s to a new TDLib instance: cut in %f seconds, copied 12412 bytes of the '
                              'database' % (bot, time.time() - t_cut))
        self.log_cm(521, 'Handed over bot %s to a new TDLib instance for restart in %f seconds; have %d delayed '
                         'queries' % (bot, time.time() - t0, delayed))
        t_retired = time.time()
        with self.cond:
            self.restarts += 1
            self.instance_start = time.time()
            # the old instance answers the held and the new requests, updates wait for the new one
            self.state = 'connecting'
            self.cond.notify_all()
        connect = self.tm['own_key'] if self.key_disabled and self.fake > 1 else self.tm['connect']
        time.sleep(min(connect, self.tm['route_timeout']))
        self.log_cm(584, 'Route requests of bot %s to the new TDLib instance %f seconds after the switch: %s' %
                    (bot, time.time() - t_retired, 'connected' if connect <= self.tm['route_timeout'] else 'timeout'))
        time.sleep(max(0.0, connect - self.tm['route_timeout']))
        self.release()
        # the old instance is closed only after the routing line
        with self.cond:
            while old & self.active and time.time() < t_retired + self.tm['retired_lifetime'] and not self.closed:
                self.cond.wait(0.05)
            lifetime = bool(old & self.active)
        self.log_client(9137, 'Close retired TDLib instance of bot %s after %f seconds%s: 0 updates dropped, 0 '
                              'forwarded, 0 duplicates skipped' %
                        (bot, time.time() - t_retired, ', because of the lifetime limit' if lifetime else ''))
        time.sleep(0.01)
        self.log_client(9156, 'Previous TDLib instance of bot %s was closed' % bot)
        if self.fake > 1:
            self.log('SessionMultiProxy.cpp', 100, 'SessionMultiProxy:2:main',
                     'Change session_count from 1 to %d' % (self.fake - 1), tag=bot)

    def cold_restart(self, t0):
        bot = self.bot_id
        self.log_client(8764, 'Start graceful restart of TDLib instance after 100 updates received in %f seconds' %
                        (time.time() - self.instance_start))
        with self.cond:
            self.state = 'pausing'
            while self.active and not self.closed:
                self.cond.wait(0.05)
            self.state = 'closing'
        self.log_client(8923, 'Close TDLib instance for restart')
        time.sleep(self.tm['cold'])
        with self.cond:
            self.restarts += 1
            self.instance_start = time.time()
            delayed = self.delayed
        self.log_cm(525, 'Closed TDLib instance of bot %s for restart in %f seconds; have %d delayed queries' %
                    (bot, time.time() - t0, delayed))
        self.release()


def run_mock(args):
    """The standalone mock: the server's variables come from the environment, as in a container."""
    lock = threading.Lock()
    with open(args.log, 'a', encoding='utf-8') as log:
        def sink(line):
            with lock:
                log.write(line + '\n')
                log.flush()
        mock = MockServer(os.environ, sink, args.http_port, args.stat_port, args.cloud_port, fault=args.fault,
                          timings=json.loads(args.timings) if args.timings else None)
        mock.start()
        stopped = threading.Event()
        signal.signal(signal.SIGTERM, lambda *_: stopped.set())
        signal.signal(signal.SIGINT, lambda *_: stopped.set())
        while not stopped.wait(0.2):
            pass
        mock.shutdown()
    return 0


# ------------------------------------------------------------------------------------------------ selftest
def fake_token(rng):
    alphabet = string.ascii_letters + string.digits + '_-'
    return '%d:%s' % (rng.randint(10 ** 9, 10 ** 10 - 1), ''.join(rng.choice(alphabet) for _ in range(35)))


def synth(expect='hot', count=3, fault=None, fake=4):
    """Synthetic events and log lines of a run, as ServerTest and the server would write them; a hot run with fake < 2
    is one of a bot with 1 main session, whose key step the server skips."""
    fault = fault or set()
    bot = '7000000001'
    token_actor = 'Client/<redacted>'
    ev = []
    log = []
    t = 1800000000.0

    def e(name, at, **fields):
        fields['t'] = at
        fields['ev'] = name
        ev.append(fields)

    def line(at, file, actor, text, tag=None):
        log.append('[ 2][t 3][%.9f][%s]%s[!%s]\t%s' % (at, file, '[#%s]' % tag if tag else '', actor, text))
    e('start', t, expect=expect, count=count, fake=fake if expect != 'cold' else 0, hooks='', interval=60,
      bot=bot, chat=-1001, user=55, tag='abc123', max_key=5.0, max_cut=0.5, image='test', inflight='upload')
    e('ready', t + 1)
    # T's first getUpdates returned the last update of an earlier run (or a post of this run with the fault)
    e('updates_start', t + 1.2, ok=1, code=200, skipped=1, last=99, chat=-1001,
      mid=1001 if 'skipped_post' in fault else 1000, text='#1 abc123' if 'skipped_post' in fault else '#3 0ld0ld')
    e('sync_send', t + 2.1, n=1, mid=900, ts=t + 2, lat=0.1, code=200, err='')
    e('upd', t + 2.2, uid=0, kind='post', chat=-1001, mid=900, text='sync 1 abc123')
    e('synced', t + 2.25, n=1, after=0.8)
    # the pre-run check: T's button message, its NOW line 2.3 s later and the owner's actions
    if 'pre_skipped' in fault:
        e('pre_check', t + 2.3, result='skipped')
    else:
        e('req', t + 2.5, kind='prompt-msg', k=0, ts=t + 2.3, te=t + 2.5, lat=0.2, code=200, ok=1, err='')
        e('prompt', t + 4.6, k=0)
        e('upd', t + 5.0, uid=0, kind='dm', chat=55, mid=500, text='m0', k=0)
        if 'pre_missing' not in fault:
            e('upd', t + 5.4, uid=0, kind='cb', qid='q0', text='b0', k=0)
            e('upd', t + 5.8, uid=0, kind='member', chat=55, date=int(t) + 5, old='member', new='kicked')
            e('upd', t + 6.6, uid=0, kind='member', chat=55, date=int(t) + 6, old='kicked', new='member')
            e('pre_check', t + 6.7, result='passed', since=t + 2.3, after=2.0)
            if 'pre_blocked' in fault:
                e('req', t + 6.1, kind='action', k=0, ts=t + 6.0, te=t + 6.1, lat=0.1, code=403, ok=0,
                  err='403 Forbidden: ' + BLOCKED_TEXT)
        else:
            e('pre_check', t + 94.6, result='missing', since=t + 2.3, missing=['b0', 'block', 'unblock'])
            e('setup_error', t + 94.6, what="pre-run check: the bot under test didn't receive b0, block, unblock in 90 "
                                            's after the NOW line')
    if (expect != 'cold' and fake > 1) or 'test_count' in fault:
        line(t + 2, 'ConfigManager.cpp:1181', 'ConfigManager',
             'TDLIB_TEST_SESSION_COUNT=%d: acting as if the server allowed %d main sessions' % (fake, fake), bot)
    gaps = {metric_key(name, (('cause', cause), ('phase', phase))): 0
            for name in (MISSING_MESSAGES, RECOVERED_MESSAGES) for phase, cause in MESSAGE_GAP_LABELS}
    checked_key = metric_key(CHECKED_MESSAGES, (('source', 'new_incoming'),))
    if 'no_gap_metrics' in fault:
        gaps = {}
    elif 'unlabeled_checked' in fault:
        checked_key = CHECKED_MESSAGES  # a server before the sources
        gaps[checked_key] = 0
    else:
        gaps.update({metric_key(CHECKED_MESSAGES, (('source', source),)): 0 for source in CHECKED_SOURCES})
        gaps.update({metric_key(REPEATED_MESSAGES, (('phase', phase),)): 0
                     for phase in ('normal', 'overlap', 'restart')})
    e('metrics', t + 3, v=dict(gaps, **{'tgbotapi_tdlib_failed_restarts_total': 0,
                                        'tgbotapi_bot_tdlib_restarts_total{bot=%s}' % bot: 0}))
    uid = [100]
    mid = [1000]
    pn = [0]

    def post(at, delay=0.2, lat=0.15, copies=1):
        pn[0] += 1
        mid[0] += 1
        e('p_send', at + lat, n=pn[0], mid=mid[0], ts=at, lat=lat, code=200, err='')
        for _ in range(copies):
            uid[0] += 1
            e('upd', at + lat + delay, uid=uid[0], kind='post', chat=-1001, mid=mid[0], text='#%d abc123' % pn[0])

    def req(kind, ts, lat=0.02, ok=1, err='', k=0, code=200, text=None):
        fields = {'text': text} if text is not None else {}
        e('req', ts + lat, kind=kind, k=k, ts=ts, te=ts + lat, lat=lat, code=code if ok else code or 400, ok=ok,
          err=err, **fields)
    for i in range(60):  # the baseline
        post(t + 10 + i, copies=0 if i == 0 and 'skipped_post' in fault else 1)
        req(('getMe', 'getChatC', 'getMe', 'getChatU', 'action')[i % 5], t + 12 + i * 0.7)
    tt = t + 100
    for k in range(1, count + 1):
        t0 = tt + 0.4
        e('trigger', tt + 0.01, k=k, code=200, n=1, attempt=0, err='', ts=tt, te=tt + 0.01)
        line(tt + (2.0 if 'clock_skew' in fault else 0.005), 'ClientManager.cpp:295', 'ClientManager',
             'Graceful restart of TDLib instance of bot %s was requested' % bot)
        line(t0, 'ClientManager.cpp:421', 'ClientManager',
             'Start graceful restart of TDLib instance of bot %s with uptime 60.1 because of request' % bot)
        e('prompt', tt + 0.3, k=k)
        key = 1.6 if 'slow_key' not in fault else 6.0
        if 'l7' in fault:
            # the decision of a usual restart, which the server made before every restart with the option was hot
            line(t0 + 0.01, 'Client.cpp:8707', token_actor,
                 'Restart TDLib instance of bot %s without hot handover: session_count is 0' % bot, bot)
        if expect == 'cold':
            # the server without the option decides nothing
            if 'l8' in fault:
                line(t0 + 0.01, 'Client.cpp:8729', token_actor, 'Skip temporary key for the next TDLib instance of bot '
                     '%s: session_count is 0' % bot, bot)
            t_cut = t0 + 1.5
            line(t_cut, 'ClientManager.cpp:525', 'ClientManager',
                 'Closed TDLib instance of bot %s for restart in 1.5 seconds; have 7 delayed queries' % bot)
            if 'hot_line' in fault:
                line(t_cut + 0.1, 'Client.cpp:9156', token_actor, 'Previous TDLib instance of bot %s was closed' % bot,
                     bot)
            if 'route_line' in fault:
                line(t_cut + 0.2, 'ClientManager.cpp:584', 'ClientManager', 'Route requests of bot %s to the new TDLib '
                     'instance 0.2 seconds after the switch: connected' % bot)
            t_switch = t_cut
            t_route = None
        else:
            no_key = expect == 'hot' and fake < 2
            if no_key or 'l8' in fault:
                # the bot has 1 main session and no temporary keys
                skip = 1.5 if 'slow_skip' in fault else 0.001
                line(t0 + skip, 'Client.cpp:8729', token_actor, 'Skip temporary key for the next TDLib instance of '
                     'bot %s: session_count is %s' % (bot, 'unknown' if 'skip_unknown' in fault else '0'), bot)
                key = skip
            if no_key and 'l1' not in fault and 'l2' not in fault:
                pass
            elif expect == 'control' or 'l2' in fault:
                line(t0 + 0.001, 'Client.cpp:8745', token_actor, 'Failed to prepare temporary key for the next TDLib '
                     'instance of bot %s in 0.0001 seconds: %s' % (bot, 'disabled' if expect == 'control' else
                                                                   'timeout'), bot)
                key = 0.001
            else:
                line(t0 + key, 'Client.cpp:8741', token_actor, 'Prepared temporary key for the next TDLib instance '
                     'of bot %s in %g seconds' % (bot, key), bot)
            line(t0 + key, 'Client.cpp:8764', token_actor, 'Start graceful restart of TDLib instance after 9 updates '
                 'received in 60 seconds', bot)
            cut = 0.11 if 'slow_cut' not in fault else 0.7
            t_cut = t0 + key + cut
            if 'no_l3' not in fault:
                line(t_cut, 'Client.cpp:9110', token_actor, 'Hand over bot %s to a new TDLib instance: cut in %g '
                     'seconds, copied 12412 bytes of the database' % (bot, cut), bot)
            t_switch = t_cut + 0.001
            line(t_switch, 'ClientManager.cpp:521', 'ClientManager', 'Handed over bot %s to a new TDLib instance for '
                 'restart in %g seconds; have 3 delayed queries' % (bot, t_switch - t0))
            if 'early_sc' in fault:
                line(t_switch + 1, 'SessionMultiProxy.cpp:100', 'SessionMultiProxy:2:main',
                     'Change session_count from 3 to 1', bot)
            t5 = t_switch + 20
            # requests go to the old instance until the new one is connected: 0.4 s with the prepared key, 1.9 s with
            # its own
            route_after, reason = (0.4 if expect == 'hot' else 1.9), 'connected'
            if 'route_timeout' in fault:
                route_after, reason = 5.0, 'timeout'
            if 'late_route_pause' in fault:
                route_after = 2.5
            if 'gap_pause' in fault:
                route_after = 3.6
            t_route = None if 'no_route' in fault else t_switch + route_after

            def route_line(at):
                line(at, 'ClientManager.cpp:584', 'ClientManager', 'Route requests of bot %s to the new TDLib instance '
                     '%g seconds after the switch: %s' % (bot, route_after, reason))
            if t_route is not None and 'route_after_l5' not in fault:
                route_line(t_route)
            if 'recreated' in fault and k == 2:
                line(t_switch + 0.5, 'ClientManager.cpp:1053', 'ClientManager', 'Create the new TDLib instance of bot '
                     '%s again' % bot)
            if 'old_closed' in fault and k == 2:
                # the new instance was closed after it was authorized: the server closes the old one without L5
                line(t_cut + 5, 'ClientManager.cpp:1061', 'ClientManager', 'Close the old TDLib instance of bot %s, '
                     'because the new one was closed' % bot)
            else:
                line(t5, 'Client.cpp:9136', token_actor, 'Close retired TDLib instance of bot %s after 20 seconds%s: '
                     '1 updates dropped (updateChatMember 1), 2 forwarded, 1 duplicates skipped' %
                     (bot, ', because of the lifetime limit' if 'lifetime' in fault else ''), bot)
                line(t5 + 0.002, 'Client.cpp:9155', token_actor, 'Previous TDLib instance of bot %s was closed' % bot,
                     bot)
                if fake > 1 or 'sc_change' in fault:
                    line(t5 + 0.003, 'SessionMultiProxy.cpp:100', 'SessionMultiProxy:2:main',
                         'Change session_count from 1 to %d' % max(fake - 1, 2), bot)
            if 'route_after_l5' in fault:
                # the old instance was closed while it still got requests
                t_route = t5 + 0.004
                route_line(t_route)
        if 'slot_error' in fault and k == 2:
            line(t_switch + 0.2, 'Client.cpp:9301', token_actor, 'Failed to read the database slot of bot %s: wrong '
                 'content' % bot, bot)
        if 'restart_stuck' in fault and k == 2:
            line(t_cut + 0.3, 'ClientManager.cpp:316', 'ClientManager', 'Restart of TDLib instance of bot %s lasts for '
                 '150.2 seconds in state closing' % bot)
        if 'cancel' in fault and k == 2:
            line(t_cut + 0.5, 'Client.cpp:8979', token_actor, "Cancel graceful restart of TDLib instance: the cut "
                 "wasn't finished in time", bot)
        # probes every 50 ms around the cut and until 3 s after the routing line, the requests delayed by the cut take
        # up to 0.15 s
        t_first = t_route if t_route is not None and 'route_after_l5' not in fault else t_switch
        p = tt - 3
        i = 0
        while p < max(t_switch, t_first) + 3:
            lat = 0.15 if t_cut - 0.15 <= p <= t_cut else 0.02
            if 'slow_requests' in fault and t_cut - 0.1 <= p <= t_cut:
                lat = 1.8
            if 'late_requests' in fault and t_cut - 0.1 <= p <= t_cut:
                lat = t_cut + 2.5 - p  # delayed by the cut and answered by the new instance after t_cut + 2
            if 'late_route_pause' in fault and t_route + 0.1 <= p < t_route + 0.15:
                lat = 1.5  # the first requests of the new instance, after the routing line 2.5 s after the switch
            if 'gap_pause' in fault and t_cut + 2.2 <= p < t_cut + 2.25:
                lat = 1.2  # answered by the old instance after t_cut + 2, before a routing line 3.6 s after the switch
            req(('getMe', 'getChatC', 'getMe', 'getChatU')[i % 4], p, lat)
            i += 1
            p += 0.05
        if 'route_getchat' in fault and k == 1:
            req('getChatC', t_first, ok=0, err='400 Bad Request: chat not found', code=400)
        req('action', t_cut + 0.5, err='403 Forbidden: ' + BLOCKED_TEXT, ok=0, code=403)
        if 'blocked_outside' in fault:
            req('action', tt + 500, err='403 Forbidden: ' + BLOCKED_TEXT, ok=0, code=403)
        if 'failed_request' in fault and k == 1:
            req('getMe', t_cut + 0.2, ok=0, err='500 Internal Server Error', code=500)
        # T sends the message a few ms after it reads the routing line; with 'early_msgc' the container's clock is ahead
        # of the host's, so the message of the last handover starts before the log time of its routing line
        msgc_at = t_first - 0.01 if 'early_msgc' in fault and k == count else t_first + 0.01
        if 'no_msgc' not in fault or k != 1:
            req('first-msgC', msgc_at, lat=0.3, k=k, text='after %d abc123' % k)
        req('fileop', t_first + 0.01, lat=1.6, k=k, ok=0 if 'fileop' in fault else 1,
            err='400 Bad Request' if 'fileop' in fault else '', text='f%d abc123' % k)
        for _ in range(0 if 'no_msgc' in fault and k == 1 else 2 if 'msg_twice' in fault and k == 1 else 1):
            e('p_obs', t_switch + 1, field='channel_post', mid=8000 + k, text='after %d abc123' % k)
        if 'fileop' not in fault:
            e('p_obs', t_switch + 2, field='channel_post', mid=8100 + k, text='f%d abc123' % k)
        if 'other_chat' in fault and k == 1:
            # a post of another channel, whose message identifier is that of a lost post of C
            uid[0] += 1
            e('upd', t_cut + 0.4, uid=uid[0], kind='post', chat=-1002, mid=mid[0] + 1, text='other')
            pn[0] += 1
            mid[0] += 1
            e('p_send', t_cut + 0.1, n=pn[0], mid=mid[0], ts=t_cut, lat=0.1, code=200, err='')
        if 'unanswered_dup' in fault and k == 1:
            pn[0] += 1
            e('p_send', t_cut + 15, n=pn[0], mid=0, ts=t_cut, lat=15, code=0, err='TimeoutError: timed out')
            for j in range(2):
                uid[0] += 1
                e('upd', t_cut + 0.5 + j, uid=uid[0], kind='post', chat=-1001, mid=mid[0] + 50 + j,
                  text='#%d abc123' % pn[0])
        for at in (tt - 0.5, t_cut - 0.2, t_cut + 0.3, t_cut + 1.3):
            post(at, delay=0.2 if not ('update_pause' in fault and at > t_cut - 0.3) else 2.0,
                 copies=2 if 'dup_post' in fault and at == t_cut + 0.3 and k == 1 else 1)
        if 'batch_inversion' in fault and k == 1:
            # two posts after the others of the handover, which reach T in one getUpdates answer, the newer one first
            at = t_cut + 2.0
            for j in (1, 2):
                e('p_send', at + 0.1 * j, n=pn[0] + j, mid=mid[0] + j, ts=at + 0.1 * (j - 1), lat=0.1, code=200,
                  err='')
            for j in (2, 1):
                uid[0] += 1
                e('upd', at + 0.5, uid=uid[0], kind='post', chat=-1001, mid=mid[0] + j, text='#%d abc123' % (pn[0] + j))
            pn[0] += 2
            mid[0] += 2
        if 'lost_post' in fault and k == 1:
            pn[0] += 1
            mid[0] += 1
            e('p_send', t_cut + 0.1, n=pn[0], mid=mid[0], ts=t_cut, lat=0.1, code=200, err='')
        # the owner's actions: m<k>, b<k>, block, unblock
        uid[0] += 1
        e('upd', tt + 0.9, uid=uid[0], kind='dm', chat=55, mid=500 + k, text='m%d' % k, k=k)
        if 'missing_button' not in fault or k != 2:
            uid[0] += 1
            e('upd', tt + 2.1, uid=uid[0], kind='cb', qid='q%d' % k, text='b%d' % k, k=k)
        for j, (old, new) in enumerate((('member', 'kicked'), ('kicked', 'member'))):
            uid[0] += 1
            e('upd', tt + 3 + j * 2.5, uid=uid[0], kind='member', chat=55, date=int(tt) + 3 + j * 3, old=old, new=new)
        if 'dup_uid' in fault and k == 1:
            e('upd', tt + 9, uid='repeat', kind='member', chat=55, date=int(tt) + 99, old='member', new='member')
        if 'no_inflight' not in fault or k != 2:
            e('inflight_start', tt - 3, k=k, what='sendDocument 45 MiB')
        t_done = t_cut - 0.5 if 'inflight_early' in fault and k == 2 else t_switch + 10
        e('inflight_done', t_done, k=k, ok=1, code=200, err='', mid=9000 + k, te=t_done, dur=t_done - tt + 3)
        for _ in range(2 if 'two_copies' in fault and k == 1 else 1):
            e('p_obs', t_switch + 11, field='channel_post', mid=9000 + k, text='v%d abc123' % k)
        tt += 60
    restarts = count if 'metrics' not in fault else count - 1
    if 'missing_message' in fault:
        gaps[metric_key(MISSING_MESSAGES, (('cause', 'retired_drop'), ('phase', 'overlap')))] = 3
        gaps[metric_key(RECOVERED_MESSAGES, (('cause', 'retired_drop'), ('phase', 'overlap')))] = 1
    if checked_key in gaps and 'blind_detector' not in fault:
        # the private messages of U between the metrics, one of them received by both instances
        gaps[checked_key] = 1 + sum(1 for x in ev if x['ev'] == 'upd' and x['kind'] == 'dm' and
                                    t + 3 + CHECKED_MARGIN < x['t'] <= tt)
        if 'partial_detector' in fault:
            gaps[checked_key] -= 2
        if checked_key != CHECKED_MESSAGES:
            gaps[metric_key(REPEATED_MESSAGES, (('phase', 'overlap'),))] = 1
    e('metrics', tt, v=dict(gaps, **{'tgbotapi_tdlib_failed_restarts_total': 0,
                                     'tgbotapi_bot_tdlib_restarts_total{bot=%s}' % bot: restarts}), final=1)
    if 'auth' in fault:
        log.append('[ 1][t 4][%.9f][Session.cpp:1][#%s][!Session:2:main]\tReceive error AUTH_KEY_UNREGISTERED' %
                   (tt, bot))
        e('abort', tt, reason='the server logged: AUTH_KEY_UNREGISTERED')
    if 'run_error' in fault:
        e('run_error', tt, what="handover 3: the bot wasn't switched in 120 s")
    e('end', tt + 40)
    ev.sort(key=lambda x: x['t'])
    # update identifiers grow in the order of receipt; a repeated one has 'uid': 'repeat'
    next_uid = 100
    for x in ev:
        if x['ev'] == 'upd':
            if x['uid'] == 'repeat':
                x['uid'] = next_uid - 1
            else:
                x['uid'] = next_uid
                next_uid += 1
    return ev, log


def selftest():
    failures = []
    checks = [0]

    def expect(cond, what):
        checks[0] += 1
        if not cond:
            failures.append(what)
            print('  FAILED: ' + what)

    def crit(rep, prefix):
        value = rep.get(prefix)
        if value is None:
            failures.append('no criterion ' + prefix)
            print('  FAILED: no criterion ' + prefix)
        return value

    # the parser on the formats of the real log (out-server smoke log of the server tests, the token redacted)
    real = [
        '[ 2][t 3][1796769919.026680231][ClientManager.cpp:421][!ClientManager]\tStart graceful restart of TDLib '
        'instance of bot 1087968824 with uptime 0.899625 because of request',
        '[ 2][t 3][1796769920.028372049][Client.cpp:8744][#1087968824][!Client/<redacted>]\tFailed to prepare '
        'temporary key for the next TDLib instance of bot 1087968824 in 1.001657 seconds: timeout',
        '[ 2][t 3][1796769920.133526086][Client.cpp:9108][#1087968824][!Client/<redacted>]\tHand over bot 1087968824 '
        'to a new TDLib instance: cut in 0.105057 seconds, copied 12412 bytes of the database',
        '[ 2][t 3][1796769920.133559226][ClientManager.cpp:521][!ClientManager]\tHanded over bot 1087968824 to a new '
        'TDLib instance for restart in 1.106882 seconds; have 1 delayed queries',
        '[ 2][t 3][1796769920.183825016][Client.cpp:9135][#1087968824][!Client/<redacted>]\tClose retired TDLib '
        'instance of bot 1087968824 after 0.050299 seconds: 0 updates dropped, 0 forwarded, 0 duplicates skipped',
        '[ 2][t 3][1796769920.185841083][Client.cpp:9154][#1087968824][!Client/<redacted>]\tPrevious TDLib instance '
        'of bot 1087968824 was closed',
        '[ 2][t12][1796769920.187029600][SessionMultiProxy.cpp:100][#1087968824][!SessionMultiProxy:2:main]\tChange '
        'session_count from 1 to 3',
        '[ 2][t12][1796769918.139245748][SessionMultiProxy.cpp:157][#1087968824][!SessionMultiProxy:2:main]\t'
        '[session_count:3]',
    ]
    kinds = [parse_log_line(line)['kind'] for line in real]
    expect(kinds == ['L0', 'L2', 'L3', 'L4', 'L5', 'L6', 'sc_change', 'sc'], 'real log lines are parsed: %s' % kinds)
    r = parse_log_line(real[2])
    expect(r['bot'] == '1087968824' and r['m'][1] == '0.105057' and r['tag'] == '1087968824' and
           abs(r['t'] - 1796769920.133526) < 1e-5, 'L3 fields')
    r = parse_log_line(real[6])
    expect(r['actor'] == 'SessionMultiProxy:2:main' and r['m'] == ('1', '3'), 'session_count change fields')
    # the tag of a bot line has the number of its TDLib instance; older servers wrote the bot only
    r = parse_log_line('[ 2][t 3][1.0][SessionMultiProxy.cpp:100][#1087968824.12][!SessionMultiProxy:2:main]\tChange '
                       'session_count from 1 to 3')
    expect(r['kind'] == 'sc_change' and r['tag'] == '1087968824.12' and get_tag_bot(r['tag']) == '1087968824' and
           get_tag_bot('1087968824') == '1087968824' and get_tag_bot('') == '', 'the tag with the instance number')
    expect(parse_log_line('[ 2][t 3][1.0][Client.cpp:1][#5_test][!Client/x]\tRestart TDLib instance of bot 5_test '
                          'without hot handover: session_count is 0')['m'] == ('5_test', 'session_count is 0'),
           'L7 of a test DC bot')
    expect(parse_log_line('x\tPrepared temporary key for the next TDLib instance of bot 5 in 1.5e-05 seconds')['kind']
           == 'L1', 'L1 with an exponent')
    # the line of the offline test hot_one_session of 2026-12-12, the token redacted
    r = parse_log_line('[ 2][t 6][1797093503.742069244][Client.cpp:8729][#1087968824][!Client/<redacted>]\tSkip '
                       'temporary key for the next TDLib instance of bot 1087968824: session_count is 1')
    expect(r['kind'] == 'L8' and r['m'] == ('1087968824', '1') and r['tag'] == '1087968824', 'L8 fields')
    expect(parse_log_line('x\tSkip temporary key for the next TDLib instance of bot 5_test: session_count is '
                          'unknown')['m'] == ('5_test', 'unknown'), 'L8 with an unknown session_count')
    expect(parse_log_line('[ 2][t 3][1.0][a.cpp:1]\tClose retired TDLib instance of bot 5 after 3600.2 seconds, '
                          'because of the lifetime limit: 1 updates dropped, 2 forwarded, 3 duplicates skipped')['m'][2]
           is not None, 'L5 with the lifetime limit')
    r = parse_log_line('[ 2][t 3][1.0][a.cpp:1]\tClose retired TDLib instance of bot 5 after 20.5 seconds: 3 updates '
                       'dropped (updateChatMember 2, updatePollAnswer 1), 4 forwarded, 1 duplicates skipped')
    expect(r['kind'] == 'L5' and r['m'] == ('5', '20.5', None, '3', 'updateChatMember 2, updatePollAnswer 1', '4', '1'),
           'L5 with the counts of the dropped updates by type: %s' % (r['m'],))
    expect(is_abort('...\tReceive error AUTH_KEY_UNREGISTERED') and is_abort('Logging out') and
           not is_abort('Truncate binlog'), 'abort patterns')
    expect(is_forbidden('Lost promise') and is_forbidden('CRC mismatch') and not is_forbidden('Hand over bot'),
           'forbidden patterns')
    # the color codes of TDLib around every line of docker logs (the live runs of 2026-12-10: 5694 of 5694 lines)
    fields = ('kind', 't', 'bot', 'm', 'tag', 'actor', 'text', 'raw')
    for line in real:
        plain = parse_log_line(line)
        for color in LOG_COLORS.values():
            colored = parse_log_line(color + line + '\x1b[0m')
            expect(all(colored[f] == plain[f] for f in fields), 'a colored line is parsed as the plain one: %r' % line)
    expect(parse_log_line('\x1b[1;33m[ 2][t 1][1796857572.906829357][telegram-bot-api.cpp:628]\tBot API 10.3 server '
                          'started\x1b[0m')['t'] == 1796857572.906829357, 'a colored line of the live log has its time')
    expect(strip_colors('\x1b[1;31m[ 1]\x1b[0m\x1b[0;1;33mx\x1b[m') == '[ 1]x', 'every color code is stripped')
    # redaction and the docker command line
    rng = random.Random(5)
    token = fake_token(rng)
    REDACT.add('0123456789abcdef0123456789abcdef')
    text = REDACT('[!Client/%s] api 0123456789abcdef0123456789abcdef other 1234567:%s' % (token, 'A' * 35))
    expect(token not in text and '0123456789abcdef' not in text and 'AAAA' not in text, 'redaction: %s' % text)
    argv = docker_run_argv('docker', 'hh-x', 'img', '/tmp/e.env', 18081, 18082, 'hh-x-data')
    expect('--env-file' in argv and '127.0.0.1:18081:8081' in argv and '127.0.0.1:18082:8082' in argv and
           'hh-x-data:/var/lib/telegram-bot-api' in argv and not any('TELEGRAM' in a for a in argv),
           'docker run arguments carry no variable')
    args = parse_args(['run', '--env-file', '/dev/null', '--fake-session-count', '4', '--test-hooks',
                       'successor_key_timeout_seconds=0'])
    env = {'HARNESS_API_ID': '12345', 'HARNESS_API_HASH': '0123456789abcdef0123456789abcdef',
           'HARNESS_BOT_TOKEN': token, 'HARNESS_POSTER_TOKEN': fake_token(rng), 'HARNESS_CHAT_ID': '-1001',
           'HARNESS_USER_ID': '55'}
    tmp = tempfile.mkdtemp(prefix='hh-selftest-')
    try:
        test = ServerTest(args, env, MockBackend(), tmp, stat_token='s' * 24)
        senv = test.server_env()
        expect(senv['TELEGRAM_API_ID'] == '12345' and senv['TELEGRAM_API_HASH'] == env['HARNESS_API_HASH'] and
               senv['TELEGRAM_HTTP_STAT_TOKEN'] == 's' * 24 and senv['TELEGRAM_TDLIB_RESTART_HOT_HANDOVER'] == 'true'
               and senv['TELEGRAM_VERBOSITY'] == '2' and senv['TDLIB_TEST_SESSION_COUNT'] == '4' and
               senv['TELEGRAM_BOT_API_TEST_HOOKS'] == 'successor_key_timeout_seconds=0' and
               token not in json.dumps(senv), 'server environment')
        for expect_mode, fake, hot_flag in (('hot', '0', True), ('cold', '0', False)):
            test.args = parse_args(['run', '--env-file', '/dev/null', '--expect', expect_mode, '--fake-session-count',
                                    fake])
            senv = test.server_env()
            expect(('TELEGRAM_TDLIB_RESTART_HOT_HANDOVER' in senv) == hot_flag and 'TDLIB_TEST_SESSION_COUNT' not in senv,
                   'the server of a %s run without the fake count %s --tdlib-restart-hot-handover' %
                   (expect_mode, 'has' if hot_flag else "doesn't have"))
        test.args = args
        path = os.path.join(tmp, 'e.env')
        write_env_file(path, senv)
        expect(oct(os.stat(path).st_mode & 0o777) == '0o600', 'the environment file has mode 600')
        # chat actions: one at a time, at most one per second from start to start, and a 429 delays the next one by
        # its retry_after (the live run of 2026-12-10 got one 429 at one action per second, outside the restarts)
        starts = []
        answers = iter([ApiResult(200, True, True, '', 0, 1.3), ApiResult(429, False, None, '429 Too Many Requests: '
                                                                         'retry after 2', 0, 0.1)] +
                       [ApiResult(200, True, True, '', 0, 0.01)] * 20)

        def fake_probe(kind, k=0):
            ts = time.time()
            starts.append((kind, ts))
            r = next(answers)
            time.sleep(r.lat)
            return r._replace(ts=ts)
        test.probe = fake_probe
        th = threading.Thread(target=test.action_loop, daemon=True)
        th.start()
        time.sleep(4.9)
        test.stop.set()
        th.join(5)
        gaps = [round(b[1] - a[1], 2) for a, b in zip(starts, starts[1:])]
        # 0: 1.3 s long; 1.3: the next one at once, 429 at 1.4; 3.4: after retry_after; 4.4
        exact = [b[1] - a[1] for a, b in zip(starts, starts[1:])]
        expect(all(kind == 'action' for kind, _ in starts) and len(gaps) == 3 and 1.29 <= gaps[0] <= 1.4 and
               2.05 <= gaps[1] <= 2.2 and 1.0 <= exact[2] <= 1.1, 'chat actions one at a time, one per second, after a '
               '429 its retry_after: gaps %s' % gaps)
        test.stop.clear()
        test.events.close()
        with open(os.path.join(tmp, 'x.txt'), 'w') as f:
            f.write('leak %s here' % token)
        leaks = scan_secrets(tmp, [token])
        with open(os.path.join(tmp, 'x.txt')) as f:
            expect(len(leaks) == 1 and token not in f.read(), 'a leaked token is found and redacted')
        try:
            check_env(dict(env, HARNESS_PRODUCTION_BOT_IDS=token.split(':')[0]))
            expect(False, 'a production bot is refused')
        except SetupError as e:
            expect('REFUSED' in str(e) and token not in str(e), 'a production bot is refused without its token')
        try:
            check_env(env)
            expect(False, 'an environment file without HARNESS_PRODUCTION_BOT_IDS is refused')
        except SetupError as e:
            expect('HARNESS_PRODUCTION_BOT_IDS' in str(e), 'an environment file without HARNESS_PRODUCTION_BOT_IDS is '
                   'refused')
        try:
            check_env(dict(env, HARNESS_PRODUCTION_BOT_IDS='none'))
            expect(True, '')
        except SetupError as e:
            expect(False, "HARNESS_PRODUCTION_BOT_IDS=none is accepted: %s" % e)
        for item in ('TELEGRAM_VERBOSITY=4', 'TELEGRAM_LOG=/tmp/x', 'TELEGRAM_LOCAL=1', 'TDLIB_TEST_SESSION_COUNT=9',
                     'TELEGRAM_TDLIB_RESTART_HOT_HANDOVER=false', 'TELEGRAM_API_HASH=x'):
            test.args.server_env = [item]
            try:
                test.server_env()
                expect(False, '--server-env %s is refused' % item)
            except SetupError:
                expect(True, '')
        test.args.server_env = ['TELEGRAM_MAX_CONNECTIONS=10']
        expect(test.server_env().get('TELEGRAM_MAX_CONNECTIONS') == '10', '--server-env takes another option')
        test.args.server_env = None
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    # the analysis
    rep = analyze(*synth('hot'))
    expect(rep.passed(), 'a clean hot run passes:\n' + rep.to_string())
    expect(crit(rep, 'no message of private chats and basic groups was missing') is True and
           'missing 0: none; recovered later 0' in rep.to_string(), 'no missing messages in a clean hot run')
    expect(crit(rep, 'the detector of missing messages received the private messages') is True and
           '(checked 4, at least 3 expected: 3 received from U, 0 prompts sent by T)' in rep.to_string(),
           'the detector received the private messages in a clean hot run:\n' + rep.to_string())
    expect('checked by the detector by source: {source=new_incoming} 4' in rep.to_string() and
           'received again by phase' in rep.to_string() and '{phase=overlap} 1' in rep.to_string() and
           '(1 dropped: updateChatMember 1, 2 forwarded, 1 duplicates)' in rep.to_string(),
           'the sources, the repeats and the dropped updates by type are reported:\n' + rep.to_string())
    rep = analyze(*synth('hot', fault={'missing_message'}))
    expect('missing 3: {cause=retired_drop,phase=overlap} 3; recovered later 1' in rep.to_string(),
           'the missing messages are reported by labels:\n' + rep.to_string())
    rep = analyze(*synth('hot', fault={'unlabeled_checked'}))
    expect(rep.passed() and crit(rep, 'the detector of missing messages received the private messages') is True and
           'received again by phase' not in rep.to_string(),
           'the checked messages of a server before the sources are counted:\n' + rep.to_string())
    rep = analyze(*synth('hot', fault={'no_gap_metrics'}))
    expect(rep.passed() and rep.get('no message of private chats and basic groups was missing') is None and
           rep.get('the detector of missing messages received') is None and
           'so missing messages of private chats and basic groups aren\'t checked' in rep.to_string(),
           'a server without the detector is reported, not failed:\n' + rep.to_string())
    rep = analyze(*synth('control'))
    expect(rep.passed(), 'a clean control run passes:\n' + rep.to_string())
    rep = analyze(*synth('cold'))
    expect(rep.passed(), 'a clean cold run passes:\n' + rep.to_string())
    rep = analyze(*synth('hot', fake=0))
    expect(rep.passed() and crit(rep, 'every handover skipped the key step at once') is True and
           crit(rep, "no 'Change session_count' line after L4") is True and
           crit(rep, 'the server ignores TDLIB_TEST_SESSION_COUNT') is True and
           rep.get('every handover prepared the successor key') is None and
           'key step skipped: session_count is 0 (L8)' in rep.to_string(),
           'a clean hot run of a bot with 1 main session passes:\n' + rep.to_string())
    for fault, prefix in [('l1', 'every handover skipped the key step at once'),
                          ('l2', 'every handover skipped the key step at once'),
                          ('slow_skip', 'every handover skipped the key step at once'),
                          ('skip_unknown', 'every handover skipped the key step at once'),
                          ('sc_change', "no 'Change session_count' line after L4"),
                          ('test_count', 'the server ignores TDLIB_TEST_SESSION_COUNT'),
                          ('l7', 'every cut took'), ('route_timeout', 'requests went to the new instance because'),
                          ('slow_requests', 'request pause <= 1.0 s'), ('lost_post', 'every post exactly once')]:
        rep = analyze(*synth('hot', fake=0, fault={fault}))
        expect(crit(rep, prefix) is False and not rep.passed(), 'hot without the key/%s fails "%s"' % (fault, prefix))
    for mode, fault, prefix in [('hot', 'l8', 'every handover prepared the successor key'),
                                ('control', 'l8', 'every handover ran without the successor key'),
                                ('cold', 'l7', 'every restart was a usual one'),
                                ('cold', 'l8', 'no hot handover line')]:
        rep = analyze(*synth(mode, fault={fault}))
        expect(crit(rep, prefix) is False and not rep.passed(), '%s/%s fails "%s"' % (mode, fault, prefix))
    # the lines of the end-of-run logOut: its own lines are expected, any other forbidden or unexpected line fails
    prefix = '[ 2][t 1][1796769920.000000000][AuthManager.cpp:948][#1][!Td]\t'
    own = [prefix + 'Logging out', prefix + 'Destroy auth key', prefix + 'Receive AUTH_KEY_UNREGISTERED']
    events, log_lines = synth('hot')
    rep = analyze(events, log_lines, logout_lines=own)
    expect(crit(rep, 'no unexpected line during the end-of-run logOut') is True and rep.passed(),
           'the lines of the logOut itself are expected:\n' + rep.to_string())
    rep = analyze(events, log_lines, logout_lines=own + [prefix + 'Binlog CRC mismatch'])
    expect(crit(rep, 'no unexpected line during the end-of-run logOut') is False and not rep.passed(),
           'a forbidden line during the logOut fails:\n' + rep.to_string())
    rep = analyze(events, log_lines)
    expect(rep.get('no unexpected line during the end-of-run logOut') is None,
           'without server-logout.log there is no criterion about it')
    cases = [
        ('hot', 'dup_post', 'every post exactly once'),
        ('hot', 'lost_post', 'every post exactly once'),
        ('hot', 'slow_key', 'every handover prepared the successor key'),
        ('hot', 'l2', 'every handover prepared the successor key'),
        ('hot', 'slow_cut', 'every cut took'),
        ('hot', 'no_l3', 'every cut took'),
        ('hot', 'lifetime', 'every retired instance closed'),
        ('hot', 'early_sc', "one 'Change session_count"),
        ('hot', 'cancel', 'no cancelled or failed restart'),
        ('hot', 'old_closed', 'no line about a closed new instance'),
        ('hot', 'old_closed', 'every retired instance closed'),
        ('hot', 'recreated', 'no line about a closed new instance'),
        ('hot', 'slot_error', 'no line about a closed new instance'),
        ('hot', 'restart_stuck', 'no line about a closed new instance'),
        ('cold', 'restart_stuck', 'no line about a closed new instance'),
        ('hot', 'blocked_outside', 'no request failed'),
        ('hot', 'failed_request', 'no request failed'),
        ('hot', 'slow_requests', 'request pause <= 1.0 s'),
        ('hot', 'late_requests', 'request pause <= 1.0 s'),
        ('hot', 'batch_inversion', 'posts in order'),
        ('hot', 'update_pause', 'update pause <= 1.0 s'),
        ('hot', 'two_copies', 'every in-flight request completed once'),
        ('hot', 'inflight_early', 'every in-flight request completed once'),
        ('hot', 'msg_twice', 'every message and file that T sent to the channel'),
        ('hot', 'other_chat', 'every post exactly once'),
        ('hot', 'unanswered_dup', 'every post exactly once'),
        ('hot', 'clock_skew', 'the clock of the container agrees'),
        ('control', 'inflight_early', 'every in-flight request completed once'),
        ('hot', 'no_inflight', 'every in-flight request completed once'),
        ('hot', 'dup_uid', 'every update_id once'),
        ('hot', 'missing_button', 'every prompted manual action was received'),
        ('hot', 'metrics', 'metrics: the restarts of the bot'),
        ('hot', 'missing_message', 'no message of private chats and basic groups was missing'),
        ('cold', 'missing_message', 'no message of private chats and basic groups was missing'),
        ('hot', 'blind_detector', 'the detector of missing messages received the private messages'),
        ('cold', 'blind_detector', 'the detector of missing messages received the private messages'),
        ('hot', 'partial_detector', 'the detector of missing messages received the private messages'),
        ('hot', 'fileop', 'the first file operation of the new instance'),
        ('hot', 'auth', 'no forbidden log line'),
        ('hot', 'run_error', 'the run completed'),
        ('cold', 'hot_line', 'no hot handover line'),
        ('cold', 'route_line', 'no hot handover line'),
        ('hot', 'route_timeout', 'requests went to the new instance because it was connected'),
        ('hot', 'no_route', 'requests went to the new instance because it was connected'),
        ('hot', 'route_after_l5', 'requests went to the new instance because it was connected'),
        ('control', 'no_route', 'requests went to the new instance after every switch'),
        ('control', 'route_after_l5', 'requests went to the new instance after every switch'),
        ('hot', 'late_route_pause', 'request pause <= 1.0 s'),
        ('hot', 'gap_pause', 'request pause <= 1.0 s'),
        ('hot', 'route_getchat', 'the first getChat(C), getChat(U) and message to C'),
        ('hot', 'no_msgc', 'the first getChat(C), getChat(U) and message to C'),
        ('cold', 'no_msgc', 'the first getChat(C), getChat(U) and message to C'),
    ]
    for mode, fault, prefix in cases:
        rep = analyze(*synth(mode, fault={fault}))
        expect(crit(rep, prefix) is False and not rep.passed(), '%s/%s fails "%s"' % (mode, fault, prefix))
    # the routing line: requests answered after the switch and before it went to the old instance
    text = analyze(*synth('hot')).to_string()
    expect(re.search(r'requests to the new instance 0\.4 s after the switch \(connected\), [1-9]\d* probes answered '
                     r'between them', text) is not None and
           'requests to the new instance: 3 of 3 handovers when it was connected, 0 at the timeout, 0 without the '
           'routing line; after the switch p50 0.400 s' in text and
           'first file operation after the routing line of handover 1' in text,
           'the routing is reported per handover:\n' + text)
    rep = analyze(*synth('control', fault={'route_timeout'}))
    expect(rep.passed() and '0 of 3 handovers when it was connected, 3 at the timeout' in rep.to_string(),
           'a control run reports a routing timeout and passes:\n' + rep.to_string())
    # the first message to C is that of its handover, also when the container's clock is ahead of the host's
    for mode in ('hot', 'control', 'cold'):
        rep = analyze(*synth(mode, fault={'early_msgc'}))
        expect(rep.passed(), 'a %s run whose last first message to C starts before the log time of its routing line '
               'passes:\n%s' % (mode, rep.to_string()))
    # a probe answered by the old instance between t_cut + 2 and a routing line 3.6 s after the switch is in the
    # request pause, also in a control run, where it is reported
    rep = analyze(*synth('control', fault={'gap_pause'}))
    expect(rep.passed() and re.search(r'request pause 1\.1[0-9]+ s', rep.to_string()) is not None,
           'a control run reports the pause before its routing line:\n' + rep.to_string())
    ev, log = synth('hot')
    expect(analyze(ev, [line.replace(': connected', ': timeout') for line in log]).get('requests went to the new '
                                                                                         'instance because') is False,
           'a routing timeout fails a hot run')
    # the start: sync posts and a post of the run that T's first getUpdates(offset=-1) skipped are foreign
    text = analyze(*synth('hot')).to_string()
    expect('ignored 0 posts not sent by the poster' in text and '(1 received in all, not counted as posts)' in text and
           'returned 1 update(s) before the run\n' in text, 'a sync post is neither a post of the run nor foreign:\n' +
           text)
    rep = analyze(*synth('hot', fault={'skipped_post'}))
    expect(rep.passed() and 'among them a post of this run, which is counted as foreign' in rep.to_string() and
           'ignored 1 posts not sent by the poster' in rep.to_string(),
           'a post of the run skipped by the first getUpdates is foreign, not lost:\n' + rep.to_string())
    ev, log = synth('hot', fault={'skipped_post'})
    rep = analyze([x for x in ev if x['ev'] != 'updates_start'], log)
    expect(crit(rep, 'every post exactly once') is False, 'without the skip, that post is lost')
    rep = analyze(*synth('hot', fault={'auth'}))
    expect(rep.aborted and 'RESULT: ABORTED' in rep.to_string(), 'an AUTH_KEY_ line aborts the run')
    for mode in ('hot', 'control', 'cold'):
        ev, log = synth(mode)
        colored = [LOG_COLORS[1 if '[ 1]' in line[:4] else 2] + line + '\x1b[0m' for line in log]
        rep = analyze(ev, colored)
        expect(rep.passed() and rep.to_string() == analyze(ev, log).to_string(),
               'a %s run whose log lines have the color codes of TDLib is analysed as without them:\n%s' %
               (mode, rep.to_string()))
    ev, log = synth('hot', fault={'auth'})
    rep = analyze(ev, [LOG_COLORS[1] + line + '\x1b[0m' for line in log])
    expect(rep.aborted, 'a colored AUTH_KEY_ line aborts the run')
    ev, log = synth('hot')
    try:
        rep = analyze(ev, log + ['Start graceful restart of TDLib instance of bot 7000000001 with uptime 1 because of '
                                 'request'])
        expect(crit(rep, 'every log line of the server about the bot has the TDLib prefix') is False,
               'a line of the bot without the TDLib prefix fails the run')
    except Exception as e:  # noqa: BLE001 - the analysis must not crash
        expect(False, 'a line of the bot without the TDLib prefix crashes the analysis: %r' % e)
    ev, log = synth('hot')
    rep = analyze(ev, log + ['[ 1][t 4][%.9f][AuthManager.cpp:1445][#7000000001][!AuthManager]\tLost authorization '
                             'because of AUTH_KEY_UNREGISTERED' % (ev[-1]['t'] + 1)])
    expect(rep.aborted and 'RESULT: ABORTED' in rep.to_string(), 'an AUTH_KEY_ line logged after the run aborts it')
    real_new = [
        '[ 2][t 3][1796769930.1][ClientManager.cpp:1061][!ClientManager]\tClose the old TDLib instance of bot '
        '1087968824_test, because the new one was closed',
        '[ 1][t 3][1796769930.2][Client.cpp:9301][#1087968824][!Client/<redacted>]\tFailed to read the database slot '
        'of bot 1087968824: wrong content',
        '[ 2][t 3][1796769930.3][ClientManager.cpp:1053][!ClientManager]\tCreate the new TDLib instance of bot '
        '1087968824 again',
        '[ 1][t 3][1796769930.4][ClientManager.cpp:316][!ClientManager]\tRestart of TDLib instance of bot 1087968824 '
        'lasts for 150.000012 seconds in state closing',
    ]
    parsed = [parse_log_line(line) for line in real_new]
    expect([(r['kind'], r['bot']) for r in parsed] ==
           [('old_closed', '1087968824_test'), ('slot_error', '1087968824'), ('recreated', '1087968824'),
            ('restart_stuck', '1087968824')], 'the unexpected lines of the server are parsed with the bot')
    ev, log = synth('hot')
    expect(crit(analyze(ev, log[:-3]), 'every requested restart started') is True, 'the last handover is partial')
    rep = analyze(*synth('control', fault={'slow_requests'}))
    expect(rep.passed(), 'the pauses of a control run are reported, not checked')
    rep = analyze(*synth('cold', fault={'inflight_early'}))
    expect(rep.passed(), 'a cold restart waits for active requests, so its in-flight request may end before the cut')
    expect('plan 11.7 A1 needs at least 50 handovers' in analyze(*synth('hot')).to_string(),
           'a hot run of fewer than 50 handovers is noted')
    ev, log = synth('cold')
    expect(analyze(ev, log + ['[ 2][t 3][%.9f][ConfigManager.cpp:1][#7000000001][!ConfigManager]\t'
                              'TDLIB_TEST_SESSION_COUNT=4: acting as if the server allowed 4 main sessions' %
                              ev[-1]['t']]).get('the server ignores TDLIB_TEST_SESSION_COUNT') is False,
           'a cold run with the fake count fails')
    # the pre-run check (k=0) is no handover: its actions are reported apart and counted once with the others
    text = analyze(*synth('hot')).to_string()
    expect('start: pre-run check of private updates (k=0, not a handover): m0 +0.4 s after NOW, b0 +0.8 s after NOW, '
           'block +1.2 s after NOW, unblock +2.0 s after NOW\n' in text and
           'every prompted manual action was received (missing: none)' in text and
           'every manual message, button and chat member update exactly once (16 keys, 0 bad)' in text,
           'the pre-run check is reported apart from the handovers:\n' + text)
    rep = analyze(*synth('hot', fault={'missing_button'}))
    expect('every prompted manual action was received (missing: b2)' in rep.to_string(),
           'the prompt of the pre-run check is no handover prompt:\n' + rep.to_string())
    # (one handover: the check of the block and the unblock takes any chat member update after the prompt)
    ev, log = synth('hot', count=1)
    p1 = [x['t'] for x in ev if x['ev'] == 'prompt' and x['k'] == 1][0]
    rep = analyze([x for x in ev if not (x['ev'] == 'upd' and x['kind'] == 'member' and p1 <= x['t'] <= p1 + 10)],
                  log)
    expect(crit(rep, 'every prompted manual action was received') is False and
           '(missing: block/unblock 1)' in rep.to_string(),
           'the block and the unblock of the pre-run check are not those of handover 1:\n' + rep.to_string())
    rep = analyze(*synth('hot', fault={'pre_blocked'}))
    expect(rep.passed() and 'USER_IS_BLOCKED while the owner kept the bot blocked after a prompt: 4' in rep.to_string(),
           'USER_IS_BLOCKED while the owner blocks the bot in the pre-run check is no failure:\n' + rep.to_string())
    rep = analyze(*synth('hot', fault={'pre_skipped'}))
    expect(rep.passed() and 'pre-run check of private updates (k=0, not a handover): skipped (--no-pre-check)' in
           rep.to_string(), 'a skipped pre-run check is reported:\n' + rep.to_string())
    rep = analyze(*synth('hot', count=0, fault={'pre_missing'}))
    expect(crit(rep, 'the run completed') is False and 'm0 +0.4 s after NOW, b0 MISSING, block MISSING, unblock '
           'MISSING; the run stopped before the first restart' in rep.to_string() and
           'every prompted manual action was received (missing: none)' in rep.to_string(),
           'a failed pre-run check is reported apart from the prompts of the handovers:\n' + rep.to_string())
    # the pre-run check of a live run: T's button message and the NOW line of k=0, then the owner's actions, or a setup
    # error that says to check the time of the actions first
    private = {'m0': {'message': {'message_id': 9, 'chat': {'id': 55, 'type': 'private'}, 'text': 'm0'}},
               'b0': {'callback_query': {'id': '77', 'data': 'b0'}},
               'block': {'my_chat_member': {'chat': {'id': 55}, 'date': 1, 'old_chat_member': {'status': 'member'},
                                            'new_chat_member': {'status': 'kicked'}}},
               'unblock': {'my_chat_member': {'chat': {'id': 55}, 'date': 2, 'old_chat_member': {'status': 'kicked'},
                                              'new_chat_member': {'status': 'member'}}}}
    for acts, timeout in (('m0 b0 block unblock', 5), ('m0', 0.6)):
        tmp = tempfile.mkdtemp(prefix='hh-selftest-')
        try:
            args = parse_args(['run', '--env-file', '/dev/null', '--prompt-lead-seconds', '0.2', '--now-delay-seconds',
                               '0', '--pre-check-timeout-seconds', str(timeout)])
            test = ServerTest(args, env, MockBackend(), tmp, stat_token='s' * 24)
            sent = []

            def fake_call(kind, method, params=None, timeout=60.0, files=None, k=0, text=None, sent=sent):
                sent.append((kind, method, params, k))
                return ApiResult(200, True, {'message_id': 1}, '', time.time(), 0.01)
            test.t_call = fake_call

            def owner(test=test, acts=acts):
                time.sleep(0.4)
                for uid, act in enumerate(acts.split()):
                    test.on_update(dict(private[act], update_id=uid), time.time())
            threading.Thread(target=owner, daemon=True).start()
            out = io.StringIO()
            error = None
            with contextlib.redirect_stdout(out):
                try:
                    test.pre_check()
                except SetupError as e:
                    error = str(e)
            test.pool.shutdown(wait=True)
            test.events.close()
            results = [x for x in test.events.lines if x['ev'] == 'pre_check']
            prompt = sent[0] if sent else None
            expect(prompt is not None and prompt[0] == 'prompt-msg' and prompt[3] == 0 and
                   prompt[2]['chat_id'] == 55 and prompt[2]['text'] == 'handover 0: when the harness says NOW, send m0, '
                   'press b0, then block and unblock the bot' and '"callback_data": "b0"' in prompt[2]['reply_markup'] and
                   'NOW: send m0 to the bot, press b0, then block and unblock the bot\n' in out.getvalue() and
                   [x['k'] for x in test.events.lines if x['ev'] == 'prompt'] == [0],
                   'the pre-run check prompts as a handover with k=0: %r\n%s' % (prompt, out.getvalue()))
            if timeout == 5:
                expect(error is None and len(results) == 1 and results[0]['result'] == 'passed',
                       'the pre-run check passes with m0, b0, the block and the unblock: %s %s' % (error, results))
            else:
                expect(error is not None and "didn't receive b0, block, unblock in 0.6 s after the NOW line" in error and
                       'Check first that the owner acted on the NOW line in time' in error and
                       '@BotFather' in error and 'set-secret HARNESS_BOT_TOKEN' in error and len(results) == 1 and
                       results[0]['missing'] == ['b0', 'block', 'unblock'],
                       'the pre-run check without b0, the block and the unblock is a setup error: %s %s' %
                       (error, results))
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    # a whole run against the mock, whose authorization of T gets no private update: a setup error, exit code 2
    tmp = tempfile.mkdtemp(prefix='hh-selftest-')
    try:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            test, rc, leaks = dry_run('no-private', 'hot', 4, '', 'no_private', 1, tmp,
                                      ['--prompt-lead-seconds', '0.5', '--pre-check-timeout-seconds', '1',
                                       '--poll-timeout-seconds', '1'])
        text = out.getvalue()
        expect(rc == EXIT_USAGE and not leaks and "SETUP ERROR: pre-run check: the bot under test didn't receive m0, b0, "
               "block, unblock in 1 s" in text and 'RESULT: FAIL' in text and
               not any(x['ev'] == 'trigger' for x in test.events.lines),
               'a run whose bot gets no private update stops before the first restart with exit code 2 (%s):\n%s' %
               (rc, text))
        for passed, what in logout_checks(test):
            expect(passed, 'after a setup error: ' + what)
        expect('end: logOut of the bot under test through the local server: OK in' in text,
               'the summary reports the logOut:\n' + text)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    # the end-of-run logOut: skipped without a login, after an abort and with a kept volume; once closed, T's API sends
    # nothing but the forced logOut, and an unsent request isn't an event
    tmp = tempfile.mkdtemp(prefix='hh-selftest-')
    try:
        args = parse_args(['run', '--env-file', '/dev/null'])
        test = ServerTest(args, env, MockBackend(), tmp, stat_token='s' * 24)
        reasons = [test.log_out_skip_reason(None)]
        test.ready = True
        reasons += [test.log_out_skip_reason(None), test.log_out_skip_reason(EXIT_ABORT)]
        test.backend = DockerBackend('docker', 'img', 'hh-x', 18081, 18082, keep_volume=True)
        reasons.append(test.log_out_skip_reason(None))
        expect("wasn't logged in" in reasons[0] and reasons[1] is None and 'aborted for safety' in reasons[2] and
               '--keep-volume' in reasons[3], 'the reasons to skip the logOut: %s' % reasons)
        test.t_api = BotApi('http://127.0.0.1:9', token)
        expect(test.quiesce() is None and test.t_api.closed, 'without active requests the logOut follows at once')
        r = test.t_call('getMe', 'getMe')
        expect(r.err == NOT_SENT and r.code == 0 and not any(x['ev'] == 'req' for x in test.events.lines),
               'a request after the end of the run is neither sent nor an event')
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            test.log_out(test.log_out_skip_reason(None))
        expect([x['result'] for x in test.events.lines if x['ev'] == 'logout'] == ['skipped'] and
               'logOut of the bot under test skipped: --keep-volume' in out.getvalue(),
               'a kept volume skips the logOut and says so:\n' + out.getvalue())
        test.events.close()
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print('selftest: %s %d checks' % ('ALL OK' if not failures else '%d FAILED of' % len(failures), checks[0]))
    return EXIT_PASS if not failures else EXIT_FAIL


# ------------------------------------------------------------------------------------------------ dry runs
DRY_SCENARIOS = [
    # name, expect, fake, hooks, fault of the mock, count, expected exit code, the criterion that must fail, more
    # arguments; the cold run has no in-flight request, as the runner's server-cold; the mock acts on the pre-run check;
    # hot-1-session is a bot with 1 main session, as the runner's server-hot-1-session
    ('hot', 'hot', 4, '', '', 3, EXIT_PASS, None, []),
    ('hot-1-session', 'hot', 0, '', '', 3, EXIT_PASS, None, []),
    ('control', 'control', 4, 'successor_key_timeout_seconds=0', '', 2, EXIT_PASS, None, []),
    ('cold', 'cold', 0, '', '', 2, EXIT_PASS, None, []),
    ('hot-1-session-lost', 'hot', 0, '', 'lost', 2, EXIT_FAIL, 'every post exactly once', ['--no-pre-check']),
    ('duplicate', 'hot', 4, '', 'duplicate', 2, EXIT_FAIL, 'every post exactly once', ['--no-pre-check']),
    ('lost', 'hot', 4, '', 'lost', 2, EXIT_FAIL, 'every post exactly once', []),
    ('route-timeout', 'hot', 4, '', 'route_timeout', 2, EXIT_FAIL, 'requests went to the new instance because it was '
     'connected', []),
    ('abort', 'hot', 4, '', 'auth', 3, EXIT_ABORT, 'no forbidden log line', []),
]
DRY_ARGS = ['--interval-seconds', '8', '--settle-seconds', '8', '--tail-seconds', '12', '--message-gap-wait-seconds',
            '14', '--post-interval-seconds', '1', '--load-interval-seconds', '0.25', '--message-interval-seconds', '3',
            '--manual-every', '2', '--upload-mib', '1', '--inflight-lead-seconds', '1', '--prompt-lead-seconds', '2',
            '--switch-timeout-seconds', '20', '--drain-timeout-seconds', '30', '--poll-timeout-seconds', '2',
            '--metrics-interval-seconds', '1', '--inflight-timeout-seconds', '60', '--pre-check-timeout-seconds', '20']


def dry_checks(lines, pre_check=True):
    """Checks of a dry run beyond the criteria of its analysis: what the run itself did."""
    by = collections.defaultdict(list)
    for e in lines:
        by[e['ev']].append(e)
    checks = []
    first_trigger = min((e['ts'] for e in by['trigger']), default=None)
    first_post = min((e['ts'] for e in by['p_send']), default=None)
    results = by['pre_check']
    if pre_check:
        checks.append((len(results) == 1 and results[0]['result'] == 'passed' and first_trigger is not None and
                       results[0]['t'] < first_trigger and first_post is not None and results[0]['t'] < first_post,
                       'the pre-run check passed (the mock acted on its prompt) before the first post of the poster and '
                       'the first restart request'))
    else:
        checks.append((len(results) == 1 and results[0]['result'] == 'skipped' and
                       all(int(p['k']) > 0 for p in by['prompt']), 'the pre-run check was skipped (--no-pre-check)'))
    started = by['updates_start'][0]['t'] if by['updates_start'] else None
    synced = by['synced'][0] if by['synced'] else None
    checks.append((started is not None and synced is not None and started < synced['t'] and
                   (first_post is None or first_post > synced['t']),
                   'the poster posted #1 only after the first getUpdates of T had returned and T had received a sync '
                   'post'))
    # the mock delivers nothing to T in its first 1.5 s, like TDLib after a new login: the first sync post is lost
    checks.append((synced is not None and int(synced['n']) >= 2,
                   'the sync covered the start of the mock, in which posts are lost (%s sync posts)' %
                   (synced['n'] if synced else 'no')))
    actions = sorted((e['ts'], e['te']) for e in by['req'] if e['kind'] == 'action')
    close = sum(1 for a, b in zip(actions, actions[1:]) if b[0] - a[0] < ACTION_INTERVAL - 0.001 or b[0] < a[1] - 0.001)
    checks.append((actions and not close, 'chat actions one at a time, at most one per second: %d actions, %d too early'
                   % (len(actions), close)))
    if not by['abort'] and not by['run_error'] and not by['setup_error']:
        # the mock exports the metrics of missing messages, so the run waits for the counting of the last handover
        wait = float(DRY_ARGS[DRY_ARGS.index('--message-gap-wait-seconds') + 1])
        tails = by['tail']
        finals = [e['t'] for e in by['metrics'] if e.get('final')]
        checks.append((len(tails) == 1 and tails[0]['last_handover_end'] > 0 and len(finals) == 1 and
                       finals[0] >= tails[0]['last_handover_end'] + wait - 0.5,
                       'the final metrics came at least %g s (--message-gap-wait-seconds) after the end of the last '
                       'handover (%s)' % (wait, '%.1f s' % (finals[0] - tails[0]['last_handover_end'])
                                          if len(tails) == 1 and len(finals) == 1 else 'no tail or final metrics')))
    return checks


def logout_checks(test, aborted=False):
    """Checks of the end-of-run logOut of a run against the mock in this process."""
    mock = test.backend.mock
    logout = [e for e in test.events.lines if e['ev'] == 'logout']
    end = [e['t'] for e in test.events.lines if e['ev'] == 'end']
    texts = []
    for path in (test.log_path, test.logout_log_path):
        try:
            with open(path, encoding='utf-8') as f:
                texts.append(f.read())
        except OSError:
            texts.append('')
    if aborted:
        return [(len(logout) == 1 and logout[0]['result'] == 'skipped' and mock.logged_out is None,
                 "an aborted run doesn't log the bot out")]
    return [(len(logout) == 1 and logout[0]['result'] == 'ok' and len(end) == 1 and end[0] <= logout[0]['t'] and
             mock.logged_out is not None and mock.after_logout == 0,
             'the bot under test was logged out after the end of the run, and no request of it followed (%d)' %
             mock.after_logout),
            ('Logging out' not in texts[0] and 'Logging out by user request' in texts[1] and not test.state.abort_reason,
             "the server's lines of the logOut are in server-logout.log, not in server.log, and didn't abort the run")]


def dry_run(name, expect, fake, hooks, fault, count, out, extra=()):
    """One whole run against the mock in this process; returns the test, its exit code and the files with a secret."""
    rng = random.Random()
    env = {'HARNESS_API_ID': '12345', 'HARNESS_API_HASH': secrets.token_hex(16), 'HARNESS_BOT_TOKEN':
           fake_token(rng), 'HARNESS_POSTER_TOKEN': fake_token(rng), 'HARNESS_CHAT_ID': '-1001234567890',
           'HARNESS_USER_ID': '555000111'}
    argv = ['run', '--env-file', '/dev/null', '--name', 'dry-' + name, '--expect', expect, '--count', str(count),
            '--fake-session-count', str(fake), '--inflight', 'none' if expect == 'cold' else 'upload'] + DRY_ARGS
    if hooks:
        argv += ['--test-hooks', hooks]
    args = parse_args(argv + list(extra))
    run_dir = os.path.join(out, 'dry-%s' % name)
    shutil.rmtree(run_dir, ignore_errors=True)
    os.makedirs(run_dir)
    backend = MockBackend(fault=fault)
    test = ServerTest(args, env, backend, run_dir)
    # P posts to the mock's cloud API, which is known only after the start
    original_start = backend.start

    def start(server_env):
        ports = original_start(server_env)
        test.cloud = 'http://127.0.0.1:%d' % backend.mock.cloud_port
        return ports
    backend.start = start
    rc = test.run()
    leaks = scan_secrets(run_dir, [env['HARNESS_BOT_TOKEN'], env['HARNESS_POSTER_TOKEN'], env['HARNESS_API_HASH'],
                                   test.stat_token])
    return test, rc, leaks


def dry(out, only=None):
    results = []
    for name, expect, fake, hooks, fault, count, want, failing, extra in DRY_SCENARIOS:
        if only and name not in only:
            continue
        print('== dry %s: expect %s, fault %s, exit code %d expected%s' % (name, expect, fault or 'none', want,
                                                                           ', ' + ' '.join(extra) if extra else ''))
        sys.stdout.flush()
        test, rc, leaks = dry_run(name, expect, fake, hooks, fault, count, out, extra)
        report = getattr(test, 'report', None)
        why = report is not None and (failing is None or report.get(failing) is False)
        checks = dry_checks(test.events.lines, pre_check='--no-pre-check' not in extra)
        checks += logout_checks(test, aborted=want == EXIT_ABORT)
        for passed, what in checks:
            print('== dry %s: %s  %s' % (name, 'PASS' if passed else 'FAIL', what))
        ok = rc == want and not leaks and why and all(passed for passed, _ in checks)
        results.append((name, rc, want, ok))
        print('== dry %s: exit code %d (expected %d)%s%s: %s' % (
            name, rc, want, ', SECRETS IN %s' % leaks if leaks else '',
            '' if failing is None else ', "%s" %s' % (failing, 'failed' if why else "DIDN'T FAIL"),
            'OK' if ok else 'FAILED'))
    bad = [r for r in results if not r[3]]
    print('DRY: %s (%d scenarios)' % ('ALL OK' if not bad else 'FAILED: ' + ', '.join(r[0] for r in bad),
                                      len(results)))
    return EXIT_PASS if not bad else EXIT_FAIL


# ------------------------------------------------------------------------------------------------ command line
def parse_args(argv):
    parser = argparse.ArgumentParser(description='Server-level live acceptance test of hot handovers (test bots '
                                                 'only); see handover/README.md')
    sub = parser.add_subparsers(dest='command')
    run = sub.add_parser('run', help='a live run in docker')
    run.add_argument('--env-file', required=True, help='the environment file of handover/run_tests.sh (mode 600)')
    run.add_argument('--out', default='.', help='the directory, in which the directory of the run is created')
    run.add_argument('--name', default='server-test', help='the name of the run and of its container')
    run.add_argument('--image', default=DEFAULT_IMAGE)
    run.add_argument('--docker', default='docker')
    run.add_argument('--expect', choices=('hot', 'control', 'cold'), default='hot',
                     help='hot: A1 with the fake count (the successor key), A8 with --fake-session-count=0 (the key '
                          'step skipped, the bot has 1 main session); control: A2, the key step disabled by a test hook; '
                          'cold: A5, the server without --tdlib-restart-hot-handover and without the fake count')
    run.add_argument('--count', type=int, default=20, help='the number of restarts')
    run.add_argument('--interval-seconds', type=float, default=60, help='seconds between restart requests, at least')
    run.add_argument('--fake-session-count', type=int, default=4,
                     help='TDLIB_TEST_SESSION_COUNT of the test image; 0 omits it')
    run.add_argument('--test-hooks', default='', help='TELEGRAM_BOT_API_TEST_HOOKS of the server')
    run.add_argument('--server-env', action='append', help='another non-secret TELEGRAM_<NAME>=<value> of the server')
    run.add_argument('--cooldown-seconds', type=int, default=10, help='TELEGRAM_TDLIB_RESTART_COOLDOWN_SECONDS')
    run.add_argument('--http-port', type=int, default=18081)
    run.add_argument('--stat-port', type=int, default=18082)
    run.add_argument('--keep-volume', action='store_true', help="keep the server's volume (the bot's database)")
    run.add_argument('--inflight', choices=('auto', 'url', 'upload', 'none'), default='auto',
                     help='auto: sendVideo by HARNESS_INFLIGHT_URL if it is set, else an upload')
    run.add_argument('--upload-mib', type=int, default=45,
                     help='the in-flight upload (the server allows 50 MB without --local)')
    run.add_argument('--inflight-lead-seconds', type=float, default=3,
                     help='seconds between the in-flight request and the restart request')
    run.add_argument('--inflight-timeout-seconds', type=float, default=900)
    run.add_argument('--manual-every', type=int, default=5,
                     help='prompt the manual actions every N handovers; 0: never')
    run.add_argument('--prompt-lead-seconds', type=float, default=8,
                     help='seconds between the button message and the restart')
    run.add_argument('--now-delay-seconds', type=float, default=0.3,
                     help='seconds between the restart request and NOW:')
    run.add_argument('--pre-check-timeout-seconds', type=float, default=90,
                     help='the pre-run check: seconds after its NOW line, in which the bot under test must receive m0, '
                          'b0 and the chat member updates of the block and the unblock; else a setup error')
    run.add_argument('--no-pre-check', action='store_true',
                     help='skip the pre-run check of private updates (when nobody acts on the NOW lines)')
    run.add_argument('--settle-seconds', type=int, default=60,
                     help='baseline after the start, before the first restart')
    run.add_argument('--tail-seconds', type=int, default=30)
    run.add_argument('--message-gap-wait-seconds', type=float, default=62,
                     help='the run lasts at least so long after the end of the last handover, if the server exports '
                          'the metrics of missing messages, which counts a message 60 s after a later one')
    run.add_argument('--switch-timeout-seconds', type=int, default=120,
                     help='seconds from the request to L4 or the cold line')
    run.add_argument('--drain-timeout-seconds', type=int, default=900, help='seconds from the request to L5')
    run.add_argument('--ready-timeout-seconds', type=int, default=120)
    run.add_argument('--sync-timeout-seconds', type=int, default=120,
                     help='seconds after getMe, in which the bot under test must receive a sync post of the poster')
    run.add_argument('--post-interval-seconds', type=float, default=5)
    run.add_argument('--load-interval-seconds', type=float, default=1, help='the probe interval outside the restarts')
    run.add_argument('--probe-interval-seconds', type=float, default=0.05,
                     help='the probe interval around the restarts')
    run.add_argument('--message-interval-seconds', type=float, default=10,
                     help='a message of T to the channel every N s')
    run.add_argument('--poll-timeout-seconds', type=int, default=20, help='the timeout of getUpdates of T')
    run.add_argument('--metrics-interval-seconds', type=float, default=5)
    run.add_argument('--max-key-seconds', type=float, default=5.0)
    run.add_argument('--max-cut-seconds', type=float, default=0.5)
    run.add_argument('--max-route-seconds', type=float, default=5.0,
                     help='hot: requests must go to the new instance this soon after the switch, because it is '
                          'connected')
    run.add_argument('--cloud-api-url', default=os.environ.get('HH_CLOUD_API_URL', ''),
                     help='offline tests only: http://127.0.0.1:<port> instead of https://api.telegram.org')
    an = sub.add_parser('analyze', help='analyse a run directory again')
    an.add_argument('dir')
    an.add_argument('--unconfirmed-ok', action='store_true',
                    help="prompted manual actions that weren't made don't fail the run")
    sub.add_parser('selftest', help='the analysis on synthetic data')
    d = sub.add_parser('dry', help='whole runs against the mock')
    d.add_argument('--out', default='')
    d.add_argument('--only', action='append')
    mock = sub.add_parser('mock', help='the mock alone')
    mock.add_argument('--http-port', type=int, required=True)
    mock.add_argument('--stat-port', type=int, required=True)
    mock.add_argument('--cloud-port', type=int, required=True)
    mock.add_argument('--log', required=True)
    mock.add_argument('--fault', default='')
    mock.add_argument('--timings', default='', help='JSON overrides of the mock timings')
    args = parser.parse_args(argv)
    if args.command is None:
        parser.print_help()
        sys.exit(EXIT_USAGE)
    if args.command == 'run':
        if args.cloud_api_url and not re.match(r'^http://127\.0\.0\.1:\d+$', args.cloud_api_url):
            parser.error('--cloud-api-url (HH_CLOUD_API_URL) must be http://127.0.0.1:<port>: the poster token is '
                         'sent there')
        if args.expect == 'cold' and args.fake_session_count:
            parser.error('--expect=cold needs --fake-session-count=0')
        if args.expect == 'control' and 'successor_key_timeout_seconds=0' not in args.test_hooks.replace(' ', ''):
            parser.error('--expect=control needs --test-hooks=successor_key_timeout_seconds=0')
        if args.expect == 'control' and args.fake_session_count < 2:
            parser.error('--expect=control needs --fake-session-count >= 2: a test bot without it has 1 main session, '
                         'so the server skips the key step anyway')
        if not re.match(r'^[a-zA-Z0-9][a-zA-Z0-9_.-]*$', args.name):
            parser.error('--name must be a valid container name')
    return args


def cmd_run(args):
    try:
        env = read_env_file(args.env_file)
        check_env(env, need_inflight_url=args.inflight == 'url')
    except (OSError, SetupError) as e:
        print('ERROR: %s' % REDACT(str(e)))
        return EXIT_USAGE
    if args.inflight == 'auto':
        args.inflight = 'url' if env.get('HARNESS_INFLIGHT_URL') else 'upload'
    stamp = time.strftime('%Y%m%d-%H%M%S')
    # run_tests.sh collects <data>/server-*, and its lock looks for running containers hh-server-*
    base = '%s-%s' % (args.name if args.name.startswith('server') else 'server-' + args.name, stamp)
    run_dir = os.path.join(args.out, base)
    os.makedirs(run_dir, mode=0o700, exist_ok=False)
    name = 'hh-' + base
    backend = DockerBackend(args.docker, args.image, name, args.http_port, args.stat_port, args.keep_volume)
    say('run directory: %s', run_dir)
    try:
        test = ServerTest(args, env, backend, run_dir)
    except SetupError as e:
        print('ERROR: %s' % REDACT(str(e)))
        return EXIT_USAGE
    signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
    return test.run()


def cmd_analyze(args):
    with open(os.path.join(args.dir, 'events.jsonl'), encoding='utf-8') as f:
        events = [json.loads(line) for line in f if line.strip()]
    with open(os.path.join(args.dir, 'server.log'), encoding='utf-8', errors='replace') as f:
        log_lines = f.read().splitlines()
    logout_lines = None
    if os.path.exists(os.path.join(args.dir, 'server-logout.log')):
        with open(os.path.join(args.dir, 'server-logout.log'), encoding='utf-8', errors='replace') as f:
            logout_lines = f.read().splitlines()
    report = analyze(events, log_lines, args.unconfirmed_ok, logout_lines)
    sys.stdout.write(REDACT(report.to_string()))
    return EXIT_ABORT if report.aborted else EXIT_PASS if report.passed() else EXIT_FAIL


def main(argv):
    args = parse_args(argv)
    try:
        if args.command == 'run':
            return cmd_run(args)
        if args.command == 'analyze':
            return cmd_analyze(args)
        if args.command == 'selftest':
            return selftest()
        if args.command == 'dry':
            out = args.out or tempfile.mkdtemp(prefix='hh-server-dry-')
            os.makedirs(out, exist_ok=True)
            print('dry runs in %s' % out)
            return dry(out, args.only)
        if args.command == 'mock':
            return run_mock(args)
    except KeyboardInterrupt:
        return EXIT_USAGE
    except Exception:  # noqa: BLE001 - an unexpected error is printed without secrets
        sys.stdout.write(REDACT(traceback.format_exc()))
        return EXIT_USAGE
    return EXIT_USAGE


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))

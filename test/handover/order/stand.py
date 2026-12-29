#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""order-test-server with one bot, whose TDLib is this module: it answers the requests of the server from FakeTdlib and
carries out hot handovers, giving the updates and answers of many runs at the chosen steps."""
import asyncio
import collections
import json
import os
import re
import shutil
import subprocess
import tempfile
import traceback

from fake_tdlib import BOT_ID, FIRST_CASE, NOW, FakeTdlib, find_case, from_case, to_case
from testlib import BOT2_ID as CHANNEL_BOT_ID, STAT_TOKEN, TOKEN, free_port

# The steps of a hot handover for the old instance, in their order: name -> the state of the Client, in which it handles
# what comes in the step. A step begins right after the answer of TDLib to a request of the Client, except "offline",
# "committed", "routed", "clean" and "closing", which end with such an answer.
STEPS = collections.OrderedDict([
    ('preparing', 'Preparing'),  # after the number of the main sessions
    ('excluded', 'Preparing'),  # after xfirst_main_session
    ('relayed', 'Preparing'),  # after xrelay_updates: TDLib copies the pushes to the next instance
    ('idle', 'Preparing'),  # after the update that the first main session is idle: both facts of the pause are known
    ('pausing', 'Pausing'),  # while the webhook is being paused; only with a webhook
    ('paused', 'Paused'),  # the ClientManager has to continue
    ('offline', 'GoingOffline'),  # before the network is disabled
    ('retiring', 'Retiring'),  # after the network was disabled
    ('kept', 'Retiring'),  # after xkeep_temp_auth_keys
    ('cut', 'Retiring+cut'),  # after xinvoke_without_updates: the update state for the next instance is saved
    ('released', 'Retiring+cut'),  # after xrelease_first_main_session
    ('copying', 'Retiring+cut+copying'),  # after setDatabaseEncryptionKey: the database is being copied
    ('committed', 'Closing+retired+target'),  # after the commit; the old instance still gets the requests of the bot
    ('routed', 'Closing+retired'),  # the next instance gets the requests
    ('clean', 'Closing+retired'),  # the old instance is idle and asks for the clean point of the relay
    ('closing', 'Closing+retired'),  # the old instance asked TDLib to close
    ('dying', 'Closing+retired+closing'),  # TDLib is closing
])
# the kinds of handovers -> the step, instead of which the handover is cancelled, because TDLib or the copy failed
KINDS = collections.OrderedDict([
    ('commit', None), ('no first session', 'excluded'), ('no relay', 'relayed'), ('no offline', 'retiring'),
    ('no kept keys', 'kept'), ('no cut', 'cut'), ('no release', 'released'), ('no save', 'copying'),
    ('no copy', 'committed')])
CANCELLED = 'cancelled'  # the step right after the cancel
STEPS[CANCELLED] = 'None'
# the steps of the next instance
UNAUTHORIZED, AUTHORIZED, CONNECTED, ALONE = 'unauthorized', 'authorized', 'connected', 'alone'
FIRST_COPIED_STEP, FIRST_REPEATED_STEP = 'relayed', 'cut'  # of the relay and of the updates with QTS

WEBHOOK_ANSWER = b'HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n'
TIMEOUT = 60  # of a step, which must come at once; only a failed test waits so long
STATISTICS_HANDLERS = ('TdOnGetStorageStatisticsFastCallback', 'TdOnGetMemoryObjectCountsCallback')
# the steps, in which the old instance gets the statistics, one after another; it isn't idle, before it gets them
STATISTICS_STEPS = [step for step in STEPS if step not in ('pausing', 'paused', 'clean', 'closing', 'dying', CANCELLED)]
OK, ERROR = '{"@type":"ok"}', '{"@type":"error","code":400,"message":"Test error"}'


def dumps(value):
    return json.dumps(value, ensure_ascii=False, separators=(',', ':'))


def update(value):
    return '[0,%s]' % (value if isinstance(value, str) else dumps(value))


def get_steps(kind):
    """The steps of the old instance in a handover of the kind."""
    names = [name for name in STEPS if name != CANCELLED]
    if KINDS[kind] is None:
        return names
    return names[:names.index(KINDS[kind])] + [CANCELLED]


class ServerDied(Exception):
    pass


class MissedStep(Exception):
    """The test was too slow for a step, which TDLib can't hold; nothing is wrong with the server."""


class Handlers:
    """The classes of the handlers of the answers of TDLib in the program by the offsets of their vtables."""

    def __init__(self, program):
        addresses, start = {}, None
        for line in subprocess.run(['nm', '-C', program], check=True, capture_output=True,
                                   text=True).stdout.splitlines():
            if line.endswith(' __executable_start'):
                start = int(line.split()[0], 16)
            match = re.match(r'([0-9a-f]+) \w vtable for telegram_bot_api::Client::(TdOn\w+Callback.*)', line)
            if match:
                addresses[int(match.group(1), 16) + 16] = match.group(2)
        assert start is not None and addresses, 'no symbols in ' + program
        self.names = {address - start: name for address, name in addresses.items()}


class TdlibConnection(asyncio.Protocol):
    """The connection of fake_client_actor.cpp."""

    def __init__(self, stand):
        self.stand, self.input = stand, b''

    def connection_made(self, transport):
        transport.set_write_buffer_limits(high=1 << 30)
        self.stand.tdlib = transport

    def data_received(self, data):
        lines = (self.input + data).split(b'\n')
        self.input = lines.pop()
        for line in lines:
            try:
                self.stand.on_line(line.decode())
            except Exception:  # an error of the test must not be lost in the event loop
                self.stand.on_error(AssertionError(traceback.format_exc()))

    def connection_lost(self, error):
        self.stand.on_error(ServerDied())


class HttpConnection(asyncio.Protocol):
    def __init__(self, pool):
        self.pool, self.input, self.answer = pool, b'', None

    def connection_made(self, transport):
        self.transport = transport

    def request(self, text, body=''):
        self.answer = asyncio.get_running_loop().create_future()
        body = body.encode()
        self.transport.write(b'%s HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer %s\r\nContent-Type: '
                             b'application/json\r\nContent-Length: %d\r\n\r\n%s' % (
                                 text.encode(), STAT_TOKEN.encode(), len(body), body))
        return self.answer

    def data_received(self, data):
        self.input += data
        end = self.input.find(b'\r\n\r\n')
        if end < 0:
            return
        size = end + 4 + int(re.search(rb'(?i)content-length: (\d+)', self.input[:end]).group(1))
        if len(self.input) >= size:
            body, self.input = self.input[end + 4:size], self.input[size:]
            answer, self.answer = self.answer, None
            self.pool.append(self)
            if not answer.done():
                answer.set_result(body.decode())

    def connection_lost(self, error):
        if self in self.pool:
            self.pool.remove(self)
        if self.answer is not None and not self.answer.done():
            self.answer.set_result('')


class Webhook(asyncio.Protocol):
    """The server of the bot, which gets the updates by the webhook."""

    def __init__(self, stand):
        self.stand, self.input = stand, b''

    def connection_made(self, transport):
        self.transport = transport

    def data_received(self, data):
        self.input += data
        while True:
            end = self.input.find(b'\r\n\r\n')
            if end < 0:
                return
            size = end + 4 + int(re.search(rb'(?i)content-length: *(\d+)', self.input[:end]).group(1))
            if len(self.input) < size:
                return
            body, self.input = self.input[end + 4:size], self.input[size:]
            self.stand.on_webhook(self.transport, body.decode())


class Run:
    """One order of the events of one case. What TDLib does for a request of the case or for an event is a group:
    updates and the answer or the last update. The group with the key group is held: its updates come in the step
    first_step and its end in the step last_step of the handover. state says, what the group has:
      new      the first updates about its objects;
      changed  the server knows an old version of all objects, and TDLib sends every update, which changes them;
      error    an error instead of the answer.
    copy_step is the step of the next instance, in which it gets the event again."""

    def __init__(self, case, state='new', group=None, first_step=None, last_step=None, copy_step=None, skipped=None):
        self.case, self.state, self.group = case, state, group
        self.first_step, self.last_step, self.copy_step = first_step, last_step or first_step, copy_step
        self.skipped = skipped  # the type of the update, which TDLib doesn't send, to check that the case needs it
        self.number = None
        self.known = {}  # instance -> what TDLib said about the objects of the case
        self.is_changed = state != 'changed'  # whether TDLib uses the last version of the objects
        self.group_counts, self.groups = collections.Counter(), []
        self.answer, self.updates = None, []
        self.is_held = False

    def get_name(self):
        name = '%s, %s' % (self.case.name, self.state)
        if self.group is not None:
            name += ' %s #%s' % (self.group[0], self.group[2]) + (
                ' for ' + self.group[1].split('<')[0] if self.group[1] else '')
        if self.first_step is not None:
            name += ' in the step ' + self.first_step
            if self.last_step != self.first_step:
                name += ' and ' + self.last_step
        if self.copy_step is not None:
            name += ', next instance ' + self.copy_step
        return name


class Stand:
    # the requests of the server itself; setBotUpdatesStatus comes, if the bot is slow
    LIFECYCLE = {'setOption', 'getOption', 'setTdlibParameters', 'checkAuthenticationBotToken', 'getMe', 'close',
                 'setNetworkType', 'setDatabaseEncryptionKey', 'getStorageStatisticsFast', 'getMemoryObjectCounts',
                 'setBotUpdatesStatus'}

    def __init__(self, program, schema, handlers, update_types, hooks='', is_local=True, has_webhook=False):
        self.program, self.schema, self.handlers, self.update_types = program, schema, handlers, update_types
        self.hooks, self.is_local, self.has_webhook = hooks, is_local, has_webhook
        self.held_webhook = None  # the updates, which the server of the bot hasn't answered, in the step "pausing"
        self.fake = FakeTdlib(schema)
        self.connections, self.pools = [], collections.defaultdict(list)  # port -> free connections
        self.tdlib, self.error, self.is_stopping = None, None, False
        self.runs, self.next_number = {}, FIRST_CASE
        self.memo = {}
        self.untagged = collections.deque()  # runs, whose requests to TDLib have no identifier of the case
        self.current = 0  # the instance, which gets the requests of the bot
        self.options = {}
        self.steps = None  # the queue of the requests of a handover, which wait for its next step
        self.held = {}  # step -> [(run, group, events)]
        self.marks, self.last_mark = {}, 0  # mark -> (instance, expected state, what the instance handled before it)
        self.states = {}  # instance -> the last known state of its Client
        self.waiters = []
        self.coverage = set()  # (kind, step, the handler or the type of the update)
        self.kind, self.old = None, 0  # the current handover and its old instance
        self.confirmed_update_id, self.unconfirmed_count = 0, 0
        self.request_count = 0
        self.statistics = collections.defaultdict(list)  # instance -> the answers, which wait for a step
        self.statistics_step = None
        self.handover_count = 0

    # the process
    async def start(self):
        self.work = tempfile.mkdtemp(prefix='order-test-')
        os.makedirs(os.path.join(self.work, TOKEN))
        with open(self.get_binlog(), 'wb') as f:
            f.write(b'the database of the fake TDLib')
        self.listener = await asyncio.get_running_loop().create_server(lambda: TdlibConnection(self), '127.0.0.1', 0)
        self.port, self.stat_port = free_port(), free_port()
        # without PATH a server, which dies, finds no gdb, with which it would print the stack for seconds
        env = dict(os.environ, ORDER_TEST_PORT=str(self.listener.sockets[0].getsockname()[1]),
                   TELEGRAM_HTTP_STAT_TOKEN=STAT_TOKEN, PATH='/nonexistent')
        env['TELEGRAM_BOT_API_TEST_HOOKS'] = 'cut_timeout_seconds=%d%s' % (
            10 * TIMEOUT, ',' + self.hooks if self.hooks else '')
        self.log = os.path.join(self.work, 'log.txt')
        with open(os.path.join(self.work, 'stderr.txt'), 'w') as stderr:
            self.process = subprocess.Popen(
                [self.program, '--api-id=1', '--api-hash=test', '-p', str(self.port), '-s', str(self.stat_port), '-d',
                 self.work, '-l', self.log, '-v', '2', '--tdlib-restart-hot-handover',
                 '--tdlib-restart-cooldown-seconds=0', *(['--local'] if self.is_local else [])],
                stdout=stderr, stderr=stderr, env=env)
        while True:
            try:
                await self.get_stat('')
                break
            except OSError:
                if self.process.poll() is not None:
                    raise ServerDied()
                await asyncio.sleep(0.01)
        params = {'allowed_updates': self.update_types}
        if self.has_webhook:
            self.webhook = await asyncio.get_running_loop().create_server(lambda: Webhook(self), '127.0.0.1', 0)
            params['url'] = 'http://127.0.0.1:%d/' % self.webhook.sockets[0].getsockname()[1]
        answer = json.loads(await self.http('setWebhook' if self.has_webhook else 'getUpdates', dumps(params)))
        assert answer['ok'], answer

    def get_binlog(self):
        """The database, which the current instance has open."""
        pointer = os.path.join(self.work, TOKEN, 'db')
        slot = open(pointer).read() if os.path.exists(pointer) else '0'
        return os.path.join(self.work, TOKEN, *(['1'] if slot == '1' else []), 'td.binlog')

    async def stop(self):
        """Stops the server gracefully; returns its exit code."""
        self.is_stopping = True
        self.process.terminate()
        code = await asyncio.wait_for(asyncio.to_thread(self.process.wait), TIMEOUT)
        self.listener.close()
        return code

    def kill(self):
        self.on_error(ServerDied())
        self.process.kill()
        self.process.wait()
        self.listener.close()

    def remove(self):
        shutil.rmtree(self.work, ignore_errors=True)

    def on_error(self, error):
        if self.is_stopping:
            return
        if self.error is None:
            self.error = error
        for connection in self.connections:
            connection.transport.abort()
        self.wake_up()

    def check_error(self):
        if self.error is not None:
            raise type(self.error)(*self.error.args) from self.error

    async def wait(self, predicate, what):
        """Waits for a fact; every line from the server and every answer of the Bot API wakes it up."""
        loop = asyncio.get_running_loop()
        end = loop.time() + TIMEOUT
        while True:
            self.check_error()
            value = predicate()
            if value:
                return value
            if loop.time() > end:
                raise AssertionError('timeout: ' + (what() if callable(what) else what))
            waiter = loop.create_future()
            self.waiters.append(waiter)
            await asyncio.wait([waiter], timeout=end - loop.time() + 0.01)

    def wake_up(self):
        waiters, self.waiters = self.waiters, []
        for waiter in waiters:
            if not waiter.done():
                waiter.set_result(None)

    # HTTP
    async def request_http(self, port, text, body=''):
        pool = self.pools[port]
        if pool:
            connection = pool.pop()
        else:
            _, connection = await asyncio.get_running_loop().create_connection(
                lambda: HttpConnection(pool), '127.0.0.1', port)
            self.connections.append(connection)
        answer = await connection.request(text, body)
        self.check_error()
        return answer

    async def http(self, method, body):
        return await self.request_http(self.port, 'POST /bot%s/%s' % (TOKEN, method), body)

    async def get_stat(self, path):
        text = await self.request_http(self.stat_port, 'GET /' + path)
        return dict(line.split('\t')[:2] for line in reversed(text.splitlines()) if '\t' in line)

    # the lines of the server
    def on_line(self, line):
        value = json.loads(line)
        getattr(self, 'on_' + value[0])(line, *value[1:])
        self.wake_up()

    def on_start(self, line, instance):
        self.current = instance
        self.send(instance, [self.authorization('WaitTdlibParameters')])

    def on_closed(self, line, instance):
        self.states[instance] = 'closed'
        # the instance can't answer anymore, if it got something after it was closed
        self.marks = {mark: value for mark, value in self.marks.items() if value[0] != instance}

    def on_mark(self, line, instance, mark, state):
        self.states[instance] = state
        if mark not in self.marks:
            return
        _, expected, _ = self.marks.pop(mark)
        if expected is not None and state != expected:
            self.on_error(AssertionError('a step has the state %s instead of %s' % (state, expected)))

    def on_request(self, line, instance, request_id, handler, request):
        self.request_count += 1
        name = request['@type']
        number = find_case(line.split(',', 4)[4])
        handler = self.handlers.names[handler]
        if number is None and name in self.LIFECYCLE:
            return self.on_lifecycle(instance, request_id, name, handler, request)
        run = self.runs[number] if number is not None else self.untagged.popleft() if self.untagged else None
        if run is None:
            raise AssertionError('the fake TDLib got a request of no case: ' + line)
        text = from_case(dumps(request), run.number)
        self.react(run, instance, request_id, name, handler, text)

    def send(self, instance, events):
        if self.error is None:
            self.tdlib.write(('["events",%d,[%s]]\n' % (instance, ','.join(events))).encode())

    def mark(self, instance, what=None, state=None):
        """An event, after which the server tells that it handled everything before it, and the state of the Client."""
        self.last_mark += 1
        self.marks[self.last_mark] = (instance, state, what)
        return '[-1,%d]' % self.last_mark

    # the bot
    def authorization(self, state):
        return update({'@type': 'updateAuthorizationState', 'authorization_state': {
            '@type': 'authorizationState' + state}})

    def connection(self, state):
        return update({'@type': 'updateConnectionState', 'state': {'@type': 'connectionState' + state}})

    def option(self, name, value):
        return update({'@type': 'updateOption', 'name': name, 'value': value})

    def bot(self, user_id=BOT_ID):
        fake = self.fake.set('user', 0)
        return dumps(fake.make('user', id=user_id, first_name='bot', last_name='', type=fake.make('userTypeBot'),
                               usernames={'@type': 'usernames', 'active_usernames': ['bot'],
                                          'editable_username': 'bot'}, upgraded_gift_colors=None, emoji_status=None))

    def on_lifecycle(self, instance, request_id, name, handler, request):
        value = request.get('value', {})
        if name == 'setOption':
            name += ' ' + request['name'] + (' on' if value.get('value') is True else '')
        elif name == 'setNetworkType':
            name += ' ' + request['type']['@type'][len('networkType'):]
        self.coverage.add((self.kind, None, handler))
        if self.steps is not None and (instance, name) in self.steps:
            self.steps[(instance, name)].append(request_id)
            return
        self.send(instance, self.get_lifecycle_answer(instance, request_id, name, request))

    def get_lifecycle_answer(self, instance, request_id, name, request):
        answer = lambda text: '[%d,%s]' % (request_id, text)
        integer = lambda value: {'@type': 'optionValueInteger', 'value': str(value)}
        if name == 'setTdlibParameters':
            events = [answer(OK), self.option('my_id', integer(BOT_ID)), self.option('unix_time', integer(NOW)),
                      self.option('group_anonymous_bot_user_id', integer(BOT_ID)),
                      self.option('channel_bot_user_id', integer(CHANNEL_BOT_ID)),
                      self.option('telegram_service_notifications_chat_id', integer(CHANNEL_BOT_ID)),
                      update('{"@type":"updateUser","user":%s}' % self.bot(CHANNEL_BOT_ID))]
            if 'xallowed_update_types' in self.options:
                events.append(self.option('xallowed_update_types', self.options['xallowed_update_types']))
            # the first instance has no database
            return events + [self.authorization('WaitPhoneNumber' if instance == 1 else 'Ready')]
        if name == 'checkAuthenticationBotToken':
            return [answer(OK), self.authorization('Ready')]
        if name == 'getMe':
            return [update('{"@type":"updateUser","user":%s}' % self.bot()), answer(self.bot()),
                    self.connection('Ready')]
        if name == 'getOption':
            return [answer(dumps(integer(4)))]
        if name == 'setOption xallowed_update_types':
            self.options[request['name']] = request['value']
            return [self.option(request['name'], request['value']), answer(OK)]
        if name in ('getStorageStatisticsFast', 'getMemoryObjectCounts'):
            event = answer(dumps(self.fake.set('user', 1).make(self.schema.constructors[name].result)))
            if self.kind is not None and instance == self.old:
                return [event]
            # waits for a step of the next handover
            self.statistics[instance].append(event)
            return []
        if name == 'close':
            return [answer(OK), self.authorization('Closing'), self.authorization('Closed')]
        return [answer(OK)]

    # the cases
    def react(self, run, instance, request_id, name, handler, request):
        """TDLib got a request of the case, or has its event, if request_id is 0."""
        is_copy = run.copy_step is not None and instance != run.instance
        if name == 'getStickerSetName':
            # the server asks for the names of several sets in an order, which depends on their identifiers, and can ask
            # for a name again, before it got the answer
            group = (name, handler, json.loads(request)['set_id'])
        else:
            run.group_counts[(name, handler, is_copy)] += 1
            group = (name, handler, run.group_counts[(name, handler, is_copy)])
        known = run.known.setdefault(instance, frozenset())
        key = (run.case.name, run.state, run.group, run.skipped, run.is_changed, is_copy, group, known, request)
        value = self.memo.get(key)
        if value is None:
            value = self.memo[key] = self.get_groups(run, is_copy, group, known, request)
        now, groups, run.known[instance], is_changed = value
        run.is_changed |= is_changed
        if now:
            self.send(instance, [to_case(now, run.number)])
        following = None
        for group, updates, last in groups:
            if group not in run.groups:
                run.groups.append(group)
            last = '[%d,%s]' % (0 if last[0] == '0' else request_id, to_case(last[1:], run.number))
            updates = [to_case(updates, run.number)] if updates else []
            if group == run.group and run.first_step is not None and not is_copy:
                run.is_held = True
                if run.first_step == run.last_step:
                    self.held.setdefault(run.first_step, []).append((run, group, updates + [last]))
                else:
                    self.held.setdefault(run.first_step, []).append((run, group, updates))
                    self.held.setdefault(run.last_step, []).append((run, group, [last]))
                following = self.held[run.last_step]
            elif following is not None:
                # what TDLib does after the answer, comes in the same step
                following.append((run, group, updates + [last]))
            else:
                self.send(instance, updates + [last, self.mark(instance, (run, group, 'at once'))])

    def get_groups(self, run, is_copy, group, known, request):
        """Returns (events, which come at once, [(group, updates, last)], what the instance knows then, whether TDLib
        uses the last version of the objects from now on); last begins with 0 for an update, with 1 for the answer."""
        case, now, updates, known = run.case, [], [], set(known)
        is_target = group == run.group and not is_copy
        fake = self.fake.set(case.chat, 1 if run.is_changed or is_target or is_copy else 0, case.variant)
        if 'objects' not in known and not (run.state == 'error' and is_target):
            known.add('objects')
            if run.state == 'changed' and not is_copy:
                fake.set(case.chat, 0)
                now += fake.introduction() + fake.full_info()
                known.add('full info')
                fake.set(case.chat, 1 if is_target else 0)
            else:
                updates += fake.introduction()
        fake.use_messages(known)
        if is_target and run.state == 'changed' and not run.is_changed:
            updates += fake.changes(known)

        name, handler, _ = group
        later = []
        if request is None:
            events = case.make(fake)
            updates += events[:-1]
            last = '0' + dumps(events[-1])
        else:
            request = json.loads(request)
            before, answer, later = fake.answer(name, request, handler)
            if name.endswith('FullInfo') and 'full info' not in known and not (run.state == 'error' and is_target):
                known.add('full info')
                updates += fake.full_info()
            if is_target and run.state == 'error':
                before, answer, later = [], json.loads(ERROR), []
            updates += before
            last = '1' + dumps(answer)
            known |= fake.get_shown_messages(answer)
        groups = [(group, updates, last)]
        is_changed = is_target
        for number, (later_updates, later_last) in enumerate(later):
            later_group = (later_last['@type'], '', number + 1)
            later_updates = list(later_updates)
            if later_group == run.group and not is_copy:
                is_changed = True
                if run.state == 'changed':
                    fake.set(case.chat, 1)
                    later_updates += fake.changes(known)
                    later_updates += fake.answer(name, request, handler)[2][number][0]
                    later_last = fake.answer(name, request, handler)[2][number][1]
                elif run.state == 'error':
                    later_last = fake.get_failure(later_last)
            groups.append((later_group, later_updates, '0' + dumps(later_last)))
        for _, items, _ in groups:
            known = fake.remember_messages(known, items)
        join = lambda items: ','.join(map(update, items))
        groups = [(key, join(item for item in items if item['@type'] != run.skipped), end)
                  for key, items, end in groups]
        return join(now), groups, frozenset(known), is_changed

    def add(self, run):
        run.number, run.instance = self.next_number, self.current
        self.next_number += 1
        self.runs[run.number] = run

    async def begin(self, run):
        """Sends the request of the case to the server or gives it the event."""
        self.add(run)
        case = run.case
        if hasattr(case, 'make'):
            return self.react(run, run.instance, 0, case.update, '', None)
        if case.is_tagged:
            asyncio.ensure_future(self.request(run))
            return None
        self.untagged.append(run)
        asyncio.ensure_future(self.request(run))
        await self.wait(lambda: run not in self.untagged or run.answer is not None,
                        'the request of ' + run.get_name())
        if run in self.untagged:
            self.untagged.remove(run)  # the server answered without TDLib
        return None

    async def request(self, run):
        try:
            text = await self.http(run.case.method, to_case(dumps(run.case.params), run.number))
        except (ServerDied, AssertionError, OSError):
            text = ''  # the test has already failed
        run.answer = from_case(text, run.number)
        self.wake_up()

    def is_finished(self, run):
        return hasattr(run.case, 'make') or run.answer is not None

    async def finish(self, runs):
        """Waits for the answers to the requests and gets all updates from the queue of the bot."""
        await self.wait(lambda: all(self.is_finished(run) for run in runs), lambda: 'no answer to ' + '; '.join(
            run.get_name() for run in runs if not self.is_finished(run))[:1000])
        request_count = -1
        while request_count != self.request_count:
            # an event can make the server send a request, which comes before the answer to the next mark
            await self.wait(lambda: not self.marks, 'the server handles all events')
            request_count = self.request_count
            self.send(self.current, [self.mark(self.current)])
            await self.wait(lambda: not self.marks, 'the server handles all events')
        if self.has_webhook:
            while 'pending_update_count' in await self.get_stat('?id=%d' % BOT_ID):
                await asyncio.sleep(0.002)
        else:
            await self.get_updates()
        for run in runs:
            del self.runs[run.number]
            run.updates.sort()

    async def get_updates(self):
        count = int((await self.get_stat('?id=%d' % BOT_ID)).get('pending_update_count', 0)) - self.unconfirmed_count
        while count > 0:
            answer = json.loads(await self.http('getUpdates', dumps({
                'offset': self.confirmed_update_id + 1, 'limit': 100, 'timeout': 0})))
            assert answer['ok'], answer
            for value in answer['result']:
                self.confirmed_update_id = value['update_id']
                self.add_update(value)
            self.unconfirmed_count = len(answer['result'])
            assert self.unconfirmed_count, 'the queue has %d updates, which getUpdates does not return' % count
            count -= self.unconfirmed_count

    def on_webhook(self, transport, body):
        self.add_update(json.loads(body))
        if self.held_webhook is None:
            transport.write(WEBHOOK_ANSWER)
        else:
            self.held_webhook.append(transport)
        self.wake_up()

    def add_update(self, value):
        del value['update_id']
        text = dumps(value)
        number = find_case(text)
        assert number in self.runs, 'an update of no case: ' + text
        self.runs[number].updates.append(from_case(text, number))

    async def run(self, runs):
        """Runs the cases without a handover."""
        for run in runs:
            await self.begin(run)
        await self.finish(runs)

    # the handover
    async def step(self, instance, name):
        """Waits until the server sends the request, which begins the next step; returns its identifier."""
        requests = self.steps[(instance, name)]
        await self.wait(lambda: requests, 'the request "%s" of the instance %d in the state %s' % (
            name, instance, self.states.get(instance)))
        return requests.popleft()

    def take(self, instance, step):
        """The events of the step with a mark after the ones of every run."""
        held = self.held.pop(step, ())
        result = [self.mark(instance, None, STEPS[step])] if held else []
        for run, group, events in held:
            self.coverage.add((self.kind, step, group[1] or group[0]))
            for event in events:
                for name in re.findall(r'"@type":"(update\w+)"', event):
                    self.coverage.add((self.kind, step, name))
            result += events + [self.mark(instance, (run, group, step))]
        if step == self.statistics_step and self.statistics[instance]:
            result += self.statistics.pop(instance)
            self.coverage.update((self.kind, step, name) for name in STATISTICS_HANDLERS)
        return result

    async def hand_over(self, kind, runs, next_runs=(), first_event=None):
        """A handover of the kind with the runs, which begin before it. next_runs are the requests, which the next
        instance answers; their copy_step tells, when they begin. first_event is the update, during whose sending to the
        webhook the handover starts."""
        self.kind, self.old = kind, self.current
        old, new = self.old, self.old + 1
        self.steps = {(old, name): collections.deque() for name in (
            'getOption', 'setOption xfirst_main_session on', 'setOption xrelay_updates on', 'setNetworkType None',
            'setOption xkeep_temp_auth_keys on', 'setOption xinvoke_without_updates on',
            'setOption xrelease_first_main_session on', 'setDatabaseEncryptionKey')}
        self.held = {}
        self.statistics_step = None
        if kind == 'commit':
            self.statistics_step = STATISTICS_STEPS[self.handover_count % len(STATISTICS_STEPS)]
            self.handover_count += 1
        self.states[old] = None
        for run in runs:
            await self.begin(run)
        await self.wait(lambda: all(run.is_held for run in runs), lambda: 'no group to hold in ' + '; '.join(
            run.get_name() for run in runs if not run.is_held)[:1000])
        if 'pausing' in self.held:
            # the webhook is paused only after the bot answered the update, which was sent to it
            self.held_webhook = []
            first_run = Run(first_event)
            runs = [*runs, first_run]
            await self.begin(first_run)
            await self.wait(lambda: self.held_webhook, 'an update of the webhook')
        self.send(old, [self.mark(old)])
        await self.wait(lambda: self.states[old] is not None, 'a mark')
        await self.get_stat('?restart=%d' % BOT_ID)

        reply = lambda request_id, text=OK: ['[%d,%s]' % (request_id, text)]
        idle = self.option('xfirst_main_session_idle', {'@type': 'optionValueBoolean', 'value': True})
        is_cancelled = False
        # (request, the step before its answer, the answer, the steps and events after it)
        for name, before, answer, after in (
                ('getOption', None, '{"@type":"optionValueInteger","value":"4"}', ('preparing',)),
                ('setOption xfirst_main_session on', None, OK, ('excluded',)),
                ('setOption xrelay_updates on', None, OK, ('relayed', idle, 'idle')),
                ('setNetworkType None', 'offline', OK, ('retiring',)),
                ('setOption xkeep_temp_auth_keys on', None, OK, ('kept',)),
                ('setOption xinvoke_without_updates on', None, OK, ('cut',)),
                ('setOption xrelease_first_main_session on', None, OK, ('released',)),
                ('setDatabaseEncryptionKey', None, OK, ('copying',))):
            request_id = await self.step(old, name)
            if name == 'setDatabaseEncryptionKey':
                await self.begin_next_runs(next_runs, UNAUTHORIZED)
                if kind in ('commit', 'no copy'):
                    self.steps[(old, 'setNetworkType Other')] = collections.deque()
                    self.steps[(new, 'getMe')] = collections.deque()
                if kind == 'no copy':
                    binlog = self.get_binlog()
                    os.rename(binlog, binlog + '.lost')
            events = self.take(old, before) if before else []
            if KINDS[kind] in after:
                is_cancelled = True
                events += reply(request_id, ERROR) + self.take(old, CANCELLED)
                # the Client sent some requests before it got the error
                events += [reply(request_id)[0] for requests in self.steps.values() for request_id in requests]
                self.steps = None
                self.send(old, events)
                break
            events += reply(request_id, answer)
            for item in after:
                events += self.take(old, item) if item in STEPS else [item]
            if 'idle' in after:
                for step in ('pausing', 'paused'):
                    if step in self.held:
                        self.send_when(old, step)
                        self.send(old, events)
                        events = []
                        await self.wait_events(old, step)
                    if step == 'pausing' and self.held_webhook is not None:
                        transports, self.held_webhook = self.held_webhook, None
                        for transport in transports:
                            transport.write(WEBHOOK_ANSWER)
            self.send(old, events)
        if kind == 'no copy':
            request_id = await self.step(old, 'setNetworkType Other')
            self.steps = None
            os.rename(binlog + '.lost', binlog)
            self.send(old, self.take(old, CANCELLED) + reply(request_id))
        elif not is_cancelled:
            await self.finish_commit(old, new, next_runs)
        self.steps = None
        await self.finish([*runs, *next_runs])
        assert self.current == (new if kind == 'commit' else old), 'the handover "%s" has a wrong end' % kind
        self.kind = None

    def send_when(self, instance, step):
        """Gives the Client the events of the step, as soon as it is in the state of the step."""
        if step in self.held:
            self.tdlib.write(('["events_when","%s",%d,[%s]]\n' % (
                STEPS[step], instance, ','.join(self.take(instance, step)))).encode())

    async def wait_events(self, instance, what):
        """Waits until the Client handled the events, which wait for its state."""
        requests = self.steps[(instance, 'setNetworkType None')]
        await self.wait(lambda: requests or not self.marks, 'the events of the step ' + what)
        if self.marks:
            # the Client is in the next state already; events, which it got in time, come before one more mark
            mark = self.last_mark + 1
            self.send(instance, [self.mark(instance)])
            await self.wait(lambda: mark not in self.marks, 'a mark')
            if self.marks:
                raise MissedStep('the step %s was too short for its events' % what)

    async def begin_next_runs(self, runs, step):
        """Sends the requests, which the next instance has to answer, while the ClientManager delays all requests."""
        runs = [run for run in runs if run.copy_step == step]
        if not runs:
            return
        for run in runs:
            assert run.case.is_tagged
            self.add(run)
            run.instance = self.current + 1
            asyncio.ensure_future(self.request(run))
        while int((await self.get_stat('?id=%d' % BOT_ID)).get('tdlib_restart_delayed_query_count', 0)) < len(runs):
            await asyncio.sleep(0.002)

    async def finish_commit(self, old, new, next_runs):
        for name in ('setOption xrelay_updates on', 'close'):
            self.steps[(old, name)] = collections.deque()
        request_id = await self.step(old, 'setNetworkType Other')
        self.send(old, self.take(old, 'committed') + ['[%d,%s]' % (request_id, OK)])

        # the next instance is authorized by the answer to getMe
        request_id = await self.step(new, 'getMe')
        self.send_again(new, UNAUTHORIZED)
        for run in next_runs:
            if run.copy_step == UNAUTHORIZED and run.state == 'changed':
                self.introduce(run, new)
        self.send(new, [update('{"@type":"updateUser","user":%s}' % self.bot()), '[%d,%s]' % (request_id, self.bot())])
        await self.go_on(new, AUTHORIZED, next_runs, (UNAUTHORIZED, AUTHORIZED))
        self.send(new, [self.connection('Ready')])
        await self.go_on(new, CONNECTED, next_runs, (CONNECTED,))

        while self.states[old] != STEPS['routed']:
            self.states[old] = None
            self.send(old, [self.mark(old)])
            await self.wait(lambda: self.states[old] is not None, 'a mark')
        self.send(old, self.take(old, 'routed'))
        request_id = await self.step(old, 'setOption xrelay_updates on')
        self.send(old, self.take(old, 'clean') + ['[%d,%s]' % (request_id, OK)])
        while not self.steps[(old, 'close')]:
            requests = self.steps[(old, 'setOption xrelay_updates on')]
            await self.wait(lambda: requests or self.steps[(old, 'close')], 'the close of the old instance')
            if requests:  # the instance got something to do and asks again
                self.send(old, ['[%d,%s]' % (requests.popleft(), OK)])
        request_id = await self.step(old, 'close')
        self.send(old, self.take(old, 'closing') + ['[%d,%s]' % (request_id, OK), self.authorization('Closing')] +
                  self.take(old, 'dying') + [self.authorization('Closed')])
        await self.wait(lambda: self.states[old] == 'closed', 'the close of the old instance')
        await self.go_on(new, ALONE, next_runs, (ALONE,))

    def send_again(self, instance, step):
        """TDLib gives the next instance the updates, which the old one got after the update state was saved, or whose
        pushes were copied to it."""
        for run in list(self.runs.values()):
            if run.copy_step == step and hasattr(run.case, 'make'):
                self.react(run, instance, 0, run.case.update, '', None)

    def introduce(self, run, instance):
        """TDLib sends all updates about the objects of the case before the Client asks about them."""
        fake = self.fake.set(run.case.chat, 0, run.case.variant)
        updates = fake.introduction() + fake.full_info()
        updates += fake.set(run.case.chat, 1).changes()
        run.known[instance], run.is_changed = frozenset(('objects', 'full info')), True
        self.send(instance, [to_case(update(item), run.number) for item in updates])

    async def go_on(self, instance, step, next_runs, finished_steps):
        """Does everything, what the next instance has to do in the step."""
        self.send_again(instance, step)
        for run in next_runs:
            if run.copy_step == step:
                await self.begin(run)
        await self.wait(lambda: all(self.is_finished(run) for run in next_runs if run.copy_step in finished_steps),
                        lambda: 'no answer to ' + '; '.join(run.get_name() for run in next_runs)[:1000])

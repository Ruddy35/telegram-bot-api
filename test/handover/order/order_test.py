#!/usr/bin/env python3
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""The order test: every kind of answer and update of TDLib at every step of a hot handover, with the object files of
the production server and a fake TDLib at the seam td::ClientActor. See VERIFICATION.md, "The order test".

Usage: order_test.py <order-test-server> [options]
  --workers=N       number of servers, which run in parallel; 4 by default
  --only=TEXT       only the runs, whose name contains the text; the lists of the sources aren't checked then
  --kind=NAME       only the handovers of the kind (stand.py, KINDS)
  --size=N          at most N runs in a handover, 1 to have a handover for every run; 1000 by default
  --show            print the answer and the updates without a handover of every case, whose name contains the text
"""
import argparse
import asyncio
import collections
import itertools
import json
import os
import re
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path[:0] = [HERE, os.path.join(ROOT, 'test')]

from cases import EVENTS, REMOTE_REQUESTS, REQUESTS, update  # noqa: E402
from stand import (ALONE, AUTHORIZED, CONNECTED, FIRST_COPIED_STEP, FIRST_REPEATED_STEP, KINDS,  # noqa: E402
                   STATISTICS_HANDLERS, STATISTICS_STEPS, STEPS, UNAUTHORIZED, Handlers, MissedStep, Run, ServerDied,
                   Stand, get_steps)
from tl_schema import Schema  # noqa: E402

MAX_CRASHES = 30  # of a worker; then the rest isn't run
LAST_STEPS = ('clean', 'closing', 'dying')  # the old instance has no requests anymore, only updates can come

# What has no case, and why. A new class, method or update of the server, which is neither here nor in the cases, fails
# the test.
EXCLUDED_HANDLERS = {
    'TdOnRestartStepCallback': 'the steps of the handover themselves',
    'TdOnRestartNetworkTypeCallback': 'the steps of the handover themselves',
    'TdOnInitCallback': 'gets the answer to setTdlibParameters at the start of an instance',
    'TdOnAuthorizationCallback': 'gets the answers, which authorize an instance, at its start',
    'TdOnCancelDownloadFileCallback': 'only logs an error; needs a server without --local, see REMOTE_REQUESTS',
    'TdOnGetStorageStatisticsFastCallback': 'has no request of the bot; is requested, when an instance is authorized, '
                                            'and answered in a step of the next handover, see STATISTICS_STEPS',
    'TdOnGetMemoryObjectCountsCallback': 'the same',
}
EXCLUDED_INSTANTIATIONS = {
    r'TdOnCheck(Message|Chat)Callback<.*check_reply_parameters<.*process_(copy|forward)_messages_query':
        'copyMessages and forwardMessages have no reply',
}
EXCLUDED_METHODS = {
    'getupdates': 'is used by the test itself', 'setwebhook': 'is used by the test itself',
    'deletewebhook': 'has no request to TDLib', 'getwebhookinfo': 'has no request to TDLib',
}
EXCLUDED_UPDATES = {
    'updateAuthorizationState': 'comes only at the start and at the end of an instance',
}


class Sources:
    """What the sources of the server and of TDLib have now."""

    def __init__(self):
        text = open(os.path.join(ROOT, 'telegram-bot-api/Client.cpp'), encoding='utf-8').read()

        def body(signature):
            start = text.index('\n' + signature)
            return text[start:text.index('\n}\n', start)]

        self.methods = re.findall(r'methods_\.emplace\("(\w+)"', text)
        self.handlers = re.findall(r'\nclass Client::(TdOn\w+Callback) ', text)
        self.updates = sorted(set(re.findall(
            r'case td_api::(update\w+)::ID:', body('void Client::on_update(object_ptr<td_api::Object> result) {'))))
        self.update_types = re.findall(r'td::Slice\("(\w+)"\)',
                                       body('td::Slice Client::get_update_type_name(UpdateType update_type) {'))
        assert self.methods and self.handlers and self.updates and self.update_types
        self.schema = Schema(os.path.join(ROOT, 'td/td/generate/scheme/td_api.tl'))
        # the updates, which the server ignores, have cases without any work
        self.ignored_updates = [name for name in self.schema.types['Update'] if name not in self.updates]


Item = collections.namedtuple('Item', 'case state group first last copy')


def is_event(case):
    return hasattr(case, 'make')


def get_class(group):
    """The class of the handler of the answer, or the type of the update."""
    return group[1].split('<')[0] or group[0]


class Worker:
    """Does one part of the plan with its own servers."""

    def __init__(self, program, sources, options):
        self.program, self.sources, self.options = program, sources, options
        self.handlers = Handlers(program)
        self.failures, self.coverage, self.counts = [], set(), collections.Counter()
        self.stand, self.stand_options = None, {}
        self.references = {}  # (name of the case, state, group) -> (answer, updates, groups)
        self.groups = []  # (case, state, group) of all cases
        self.deadly = set()  # the situations, in which the server died; they aren't repeated
        self.ignored = [update(name, 'user', None) for name in sources.ignored_updates]

    async def start(self, **stand_options):
        self.stand_options = stand_options
        self.stand = Stand(self.program, self.sources.schema, self.handlers, self.sources.update_types, **stand_options)
        await self.stand.start()

    async def stop(self):
        code = await self.stand.stop()
        self.coverage |= self.stand.coverage
        if code != 0:
            self.fail('the end of the server', 'exit code %d, see %s' % (code, self.stand.work))
        elif not self.failures:
            self.stand.remove()

    async def restart(self, need_files):
        """A new server instead of one, which died or is in the middle of a handover."""
        self.coverage |= self.stand.coverage
        self.stand.kill()
        if not need_files:
            self.stand.remove()
        await self.start(**self.stand_options)

    def fail(self, name, text):
        self.failures.append((name, text))

    # without a handover
    async def run_all(self, runs):
        for start in range(0, len(runs), 1000):
            await self.stand.run(runs[start:start + 1000])

    async def get_references(self, cases):
        """Runs every case without a handover: what the bot gets then, is right in every order of a handover."""
        assert len({case.name for case in cases}) == len(cases), 'two cases have the same name'
        runs = [Run(case) for case in cases]
        await self.run_all(runs)
        self.add_references(runs)
        for run in runs:
            case = run.case
            if is_event(case):
                expected = [] if case.bot_api is None else [case.bot_api]
                actual = [next(iter(json.loads(value))) for value in run.updates]
                if actual != expected:
                    self.fail(case.name, 'the bot got %s instead of %s without a handover' % (actual, expected))
            elif json.loads(run.answer)['ok'] != case.is_ok:
                self.fail(case.name, 'the answer without a handover is ' + run.answer[:300])
        groups = [(case, state, group) for case in cases for state in ('new', 'changed', 'error')
                  for group in self.references[(case.name, 'new', None)][2]
                  if state == 'new' or state == 'error' and self.can_fail(group) or
                  state == 'changed' and case not in self.ignored]
        runs = [Run(case, state, group) for case, state, group in groups if state != 'new']
        await self.run_all(runs)
        self.add_references(runs)
        return groups

    @staticmethod
    def can_fail(group):
        return group[1] != '' or group[0] in ('updateMessageSendSucceeded', 'updateStoryPostSucceeded', 'updateFile')

    def add_references(self, runs):
        for run in runs:
            self.references[(run.case.name, run.state, run.group)] = (run.answer, run.updates, run.groups)

    async def check_visibility(self):
        """If TDLib doesn't send an update, which changes an object, at least one answer must be wrong; otherwise the
        test couldn't notice, that the server handles the update too late."""
        cases = [case for case in REQUESTS if case.method in ('getChat', 'sendMessage', 'editMessageText',
                                                              'getChatMemberCount') and not case.variant]
        runs = []
        for case in cases:
            for group in self.references[(case.name, 'new', None)][2]:
                names = {item['@type'] for item in self.stand.fake.set(case.chat, 1).changes([('message', 1)])}
                if group[0] == 'getChat':
                    names.remove('updateChatTitle')  # the server compares the title with the one of the answer
                runs += [Run(case, 'changed', group, skipped=name) for name in sorted(names)]
        await self.run_all(runs)
        visible = {run.skipped for run in runs
                   if run.answer != self.references[(run.case.name, 'changed', run.group)][0]}
        for name in sorted({run.skipped for run in runs} - visible):
            self.fail(name, 'no answer depends on the update, so the test can not notice that it comes too late')
        self.counts['checked updates'] = len({run.skipped for run in runs})

    # the plan: kind -> items; it is the same in every worker, which takes its share of it
    def get_plan(self):
        """Every group in every step of a handover, and for one case of every class of handlers and every update also
        the updates in one step and the answer in a later one, and all kinds of cancelled handovers."""
        plan = collections.OrderedDict((kind, []) for kind in KINDS)
        classes = set()
        for case, state, group in self.groups:
            is_own = is_event(case) and group[0] == case.update  # the event itself, not an answer about its objects
            is_first = (state, get_class(group)) not in classes
            classes.add((state, get_class(group)))
            for kind in KINDS:
                steps = [step for step in get_steps(kind) if step != 'pausing' and (is_own or step not in LAST_STEPS)]
                if kind != 'commit' and (not is_first and not is_own or case in self.ignored):
                    continue
                for first, last in itertools.combinations_with_replacement(steps, 2):
                    if first == last or is_first and state != 'error' and case not in self.ignored:
                        plan[kind] += self.get_items(kind, case, state, group, first, last, is_own)
        return plan

    @staticmethod
    def get_items(kind, case, state, group, first, last, is_own):
        """With what the next instance gets from TDLib, before its authorization or later. A push, which the old instance
        gets after the relay started, is copied, but an update from the answer to one of its requests isn't, and without
        session continuation there is no relay: then only the old instance can deliver it."""
        copies = [None]
        if kind == 'commit' and is_own and case.bot_api is not None:
            names = list(STEPS)
            if names.index(last) >= names.index(FIRST_REPEATED_STEP if case.has_qts else FIRST_COPIED_STEP):
                copies = [UNAUTHORIZED, CONNECTED]
                if not case.has_qts and last not in ('closing', 'dying'):
                    copies.append(None)
        return [Item(case, state, group, first, last, copy) for copy in copies]

    def get_webhook_plan(self):
        """The step "pausing", which exists only with a webhook, and the delivery of every update by the webhook."""
        result, classes = [], set()
        steps = [step for step in get_steps('commit') if step not in LAST_STEPS]
        for case, state, group in self.groups:
            is_own = is_event(case) and group[0] == case.update
            is_first = (state, get_class(group)) not in classes
            classes.add((state, get_class(group)))
            if case in self.ignored:
                continue
            for first, last in itertools.combinations_with_replacement(steps, 2):
                if 'pausing' in (first, last) and is_first and (first == last or state != 'error') or (
                        is_own and first == last):
                    result += self.get_items('commit', case, state, group, first, last, is_own)
        return {'commit': result}

    async def run_matrix(self):
        await self.start(hooks='restart_continue_delay_seconds=0.3')
        self.groups = await self.get_references([*REQUESTS, *EVENTS, *self.ignored])
        if self.options.worker == 0:
            await self.check_visibility()
        await self.run_plan(self.get_plan())
        await self.stop()

    async def run_webhook(self):
        await self.start(hooks='restart_continue_delay_seconds=0.3', has_webhook=True)
        await self.run_plan(self.get_webhook_plan())
        await self.stop()

    async def run_next_instance(self):
        """Requests, which the next instance answers, and which begin before its authorization, before it is connected,
        and before and after the old instance is closed. In the state "changed" TDLib sends all updates about the
        objects before the authorization, otherwise with the answers."""
        # the requests are routed to the next instance at once
        await self.start(hooks='successor_connect_timeout_seconds=0')
        items = [Item(case, state, None, None, None, step) for case in REQUESTS for state, step in (
            ('new', UNAUTHORIZED), ('changed', UNAUTHORIZED), ('new', AUTHORIZED), ('new', CONNECTED), ('new', ALONE))
                 if case.is_tagged or step != UNAUTHORIZED]
        await self.run_plan({'commit': items}, is_next=True)
        await self.stop()

    async def run_remote(self):
        await self.start(is_local=False)
        groups = await self.get_references(REMOTE_REQUESTS)
        steps = [step for step in get_steps('commit') if step not in ('pausing', 'paused', *LAST_STEPS)]
        await self.run_plan({'commit': [Item(*group, step, step, None) for group in groups for step in steps]})
        await self.stop()

    async def run(self):
        for part in (self.run_matrix, self.run_webhook, self.run_next_instance, self.run_remote):
            start = time.time()
            self.crash_count = 0
            try:
                await part()
            except (ServerDied, AssertionError, OSError) as error:
                self.on_crash('without a handover', error)
                self.stand.kill()
            self.counts['seconds of ' + part.__name__] = time.time() - start
            if not self.groups:
                return  # the cases don't work even without a handover

    async def run_plan(self, plan, is_next=False):
        for kind, items in plan.items():
            if self.options.kind in (None, kind):
                items = [item for item in items[self.options.worker::self.options.workers]
                         if self.options.only in Run(*item[:5], copy_step=item.copy).get_name()]
                await self.run_kind(kind, items, is_next)

    async def run_kind(self, kind, items, is_next):
        size = self.options.size
        items = self.skip_deadly(items)
        batches = [items[start:start + size] for start in range(0, len(items), size)]
        while batches:
            batch = batches.pop(0)
            try:
                await self.check(kind, batch, is_next)
                self.counts['handovers'] += 1
            except MissedStep as error:
                self.counts['missed steps'] += 1
                await self.restart(need_files=False)
                if len(batch) == 1 or self.counts['missed steps'] > MAX_CRASHES:
                    self.fail(kind, str(error))
                    return
                batches[:0] = [batch[:len(batch) // 2], batch[len(batch) // 2:]]
            except (ServerDied, AssertionError, OSError) as error:
                culprit = self.on_crash(kind, error)
                self.crash_count += 1
                await self.restart(need_files=True)
                if culprit is None:
                    batch = []
                else:
                    self.deadly.add(get_situation(culprit.state, culprit.group, culprit.last_step))
                    batch = self.skip_deadly(batch)
                    batches = list(filter(None, map(self.skip_deadly, batches)))
                if self.crash_count >= MAX_CRASHES:
                    self.fail(kind, '%d runs are skipped after %d failures of the server' % (
                        len(batch) + sum(map(len, batches)), self.crash_count))
                    return
                if batch:
                    batches.insert(0, batch)

    def skip_deadly(self, items):
        result = [item for item in items if get_situation(item.state, item.group, item.last) not in self.deadly]
        self.counts['skipped'] += len(items) - len(result)
        return result

    async def check(self, kind, items, is_next):
        """A handover of the kind with the runs."""
        runs = [Run(*item[:5], copy_step=item.copy) for item in items]
        first_event = EVENTS[0] if self.stand.has_webhook else None
        await self.stand.hand_over(kind, [] if is_next else runs, runs if is_next else [], first_event)
        for item, run in zip(items, runs):
            key = (item.case.name, item.state, item.group)
            if item.state == 'new' or is_next:
                key = (item.case.name, 'new', None)
            answer, updates, groups = self.references[key]
            self.counts['runs'] += 1
            if run.answer != answer:
                self.fail('%s: %s' % (kind, run.get_name()), 'a wrong answer: ' + compare(run.answer, answer))
            elif len(run.updates) == len(updates) == 1 and run.updates != updates:
                self.fail('%s: %s' % (kind, run.get_name()), 'a wrong update: ' + compare(run.updates[0], updates[0]))
            elif run.updates != updates:
                self.fail('%s: %s' % (kind, run.get_name()), 'the bot got %s instead of %s' % (
                    describe(run.updates), describe(updates)))
            elif item.copy is None and item.last not in LAST_STEPS and sorted(run.groups) != sorted(groups):
                self.fail('%s: %s' % (kind, run.get_name()), 'the server and TDLib did %s instead of %s' % (
                    ', '.join(sorted(map(get_class, run.groups))), ', '.join(sorted(map(get_class, groups)))))

    def on_crash(self, kind, error):
        """Reports the run, whose event the server couldn't handle: the first one, whose mark didn't come back."""
        name, text, culprit = kind, str(error), None
        if isinstance(error, ServerDied):
            lines = [line for line in open(self.stand.log, errors='replace') if line.startswith('[ 0]')]
            text = 'the server died: ' + (get_check(lines[0]) if lines else 'see %s/stderr.txt' % self.stand.work)
            left = [value[2] for _, value in sorted(self.stand.marks.items()) if value[2] is not None]
            if left:
                culprit, group, step = left[0]
                name = '%s: %s, %s %s' % (kind, culprit.get_name(), get_class(group), step)
        self.fail(name, text)
        return culprit


def get_situation(state, group, step):
    """Is the same for the runs, in which the server handles the same kind of an answer in the same state."""
    return group and (state, get_class(group), STEPS.get(step))


def get_check(line):
    match = re.search(r'\[(\w+\.\w+:\d+)\].*?\t(.*)', line)
    return '%s %s' % match.groups() if match else line.strip()[:300]


def get_differences(actual, expected, path=''):
    """The fields, in which two JSON values differ: ["path: value instead of value"]."""
    if isinstance(actual, dict) and isinstance(expected, dict):
        return [text for key in dict.fromkeys([*expected, *actual])
                for text in get_differences(actual.get(key), expected.get(key), path + '.' + key if path else key)]
    if isinstance(actual, list) and isinstance(expected, list) and len(actual) == len(expected):
        return [text for number, values in enumerate(zip(actual, expected))
                for text in get_differences(*values, '%s[%d]' % (path, number))]
    return [] if actual == expected else ['%s: %s instead of %s' % (
        path, *(json.dumps(value)[:100] for value in (actual, expected)))]


def compare(actual, expected):
    differences = get_differences(json.loads(actual or 'null'), json.loads(expected or 'null'))
    return ', '.join(differences[:12]) + (', and %d more' % (len(differences) - 12) if len(differences) > 12 else '')


def describe(updates):
    return ', '.join('%d %s' % (count, value[:200])
                     for value, count in collections.Counter(updates).items()) or 'nothing'


def check_completeness(sources, instantiations, coverage):
    """Compares what was done with the sources; returns the descriptions of what is missing."""
    result = []
    done = collections.defaultdict(set)  # (kind, step) -> handlers and updates
    for kind, step, name in coverage:
        if step is not None:
            done[(kind, step)].update((name, name.split('<')[0]))
    places = [(kind, step) for kind in KINDS for step in get_steps(kind)
              if step not in LAST_STEPS and (kind == 'commit' or step != 'pausing')]

    def check(what, names, has_case, excluded, checked_places=()):
        for name in names:
            missing = ['the step "%s" of the handover "%s"' % (step, kind) for kind, step in checked_places
                       if name not in done[(kind, step)]]
            if name in excluded:
                continue
            if not has_case(name):
                result.append('%s %s has no case in test/handover/order/cases.py' % (what, name[:300]))
            elif missing:
                result.append('%s %s was not handled in %s' % (what, name, ', '.join(missing)))
        for name in sorted(set(excluded) - set(names)):
            result.append('%s %s is excluded in order_test.py, but the sources do not have it' % (what, name))

    methods = {case.method.lower() for case in REQUESTS}
    check('the method', sources.methods, lambda name: name in methods, EXCLUDED_METHODS)
    update_types = {case.bot_api for case in EVENTS}
    check('the type of updates of the Bot API', sources.update_types, lambda name: name in update_types, {})
    everything = set.union(*done.values())
    # a class, which the compiler left out of the program, isn't used
    used_handlers = {name.split('<')[0] for name in instantiations}
    check('the handler', [name for name in sources.handlers if name in used_handlers],
          lambda name: name in everything, EXCLUDED_HANDLERS, places)
    check('the handler', STATISTICS_HANDLERS, lambda name: name in everything, {},
          [('commit', step) for step in STATISTICS_STEPS])
    check('the update', sources.updates, lambda name: name in everything, EXCLUDED_UPDATES, places)
    # every instantiation of a handler continues another request
    check('the handler', [name for name in sorted(instantiations) if '<' in name and
                          not any(re.match(pattern, name) for pattern in EXCLUDED_INSTANTIATIONS)],
          lambda name: name in everything, {})
    return result


async def run_worker(options, sources):
    worker = Worker(options.program, sources, options)
    await worker.run()
    with open(options.output, 'w') as f:
        json.dump({'failures': worker.failures, 'coverage': list(worker.coverage), 'counts': worker.counts}, f)


async def show(options, sources):
    worker = Worker(options.program, sources, options)
    await worker.start()
    await worker.get_references([case for case in [*REQUESTS, *EVENTS] if options.only in case.name])
    for (name, state, group), (answer, updates, groups) in worker.references.items():
        print('%s, %s%s\n  %s\n  answer: %s\n  updates: %s' % (
            name, state, ' ' + group[0] if group else '', ' '.join(map(get_class, groups)), answer, updates))
    await worker.stop()


def main():
    parser = argparse.ArgumentParser(usage=__doc__)
    parser.add_argument('program', type=os.path.abspath)
    parser.add_argument('--workers', type=int, default=4)
    parser.add_argument('--only', default='')
    parser.add_argument('--kind', choices=list(KINDS))
    parser.add_argument('--size', type=int, default=1000)
    parser.add_argument('--show', action='store_true')
    parser.add_argument('--worker', type=int)  # the program runs itself with these options
    parser.add_argument('--output')
    options = parser.parse_args()
    sources = Sources()
    if options.show:
        return asyncio.run(show(options, sources))
    if options.worker is not None:
        return asyncio.run(run_worker(options, sources))

    start = time.time()
    failures, coverage, counts = [], set(), collections.Counter()
    with tempfile.TemporaryDirectory(prefix='order-test-results-') as work:
        workers = []
        for number in range(options.workers):
            output = os.path.join(work, '%d.json' % number)
            workers.append((output, subprocess.Popen([sys.executable, os.path.abspath(__file__), *sys.argv[1:],
                                                      '--worker=%d' % number, '--output=' + output])))
        for number, (output, process) in enumerate(workers):
            if process.wait() != 0:
                failures.append(('worker %d' % number, 'exit code %d' % process.returncode))
                continue
            with open(output) as f:
                result = json.load(f)
            failures += result['failures']
            coverage.update(map(tuple, result['coverage']))
            counts.update(result['counts'])
    if not failures and not options.only and not options.kind:
        failures += [('the test is incomplete', text) for text in check_completeness(
            sources, set(Handlers(options.program).names.values()), coverage)]
    for name, text in failures[:100]:
        print('FAILED %s\n    %s' % (name, text))
    crashes = collections.Counter(re.sub('^the server died: ', '', text) for _, text in failures
                                  if text.startswith('the server died'))
    for text, count in crashes.most_common():
        print('%d times the server died: %s' % (count, text))
    if counts['skipped']:
        print('%d runs were skipped, because the server died in the same situation' % counts['skipped'])
    print('%d runs in %d handovers, %d cases, %.0f s, %d failures%s' % (
        counts['runs'], counts['handovers'], len(REQUESTS) + len(EVENTS) + len(sources.ignored_updates),
        time.time() - start, len(failures),
        ', %d handovers were repeated in parts' % counts['missed steps'] if counts['missed steps'] else ''))
    print({name: round(value / options.workers, 1) for name, value in counts.items() if name.startswith('seconds')})
    if failures:
        sys.exit(1)
    print('ALL ORDERS ARE RIGHT')


if __name__ == '__main__':
    main()

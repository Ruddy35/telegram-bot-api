#!/usr/bin/env python3
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""Takes back the fixes of the hot handover one by one and shows, which test notices it (VERIFICATION.md, "Mutations").

Every mutation changes one place of the server or of the patched TDLib. The script compiles only the changed file, with
the command of the build directory, links the program of the test with it and runs the test, which must fail, while the
same test without a mutation must pass. The sources and the build directories aren't changed. A mutation, whose test
passes, or whose place isn't in the sources anymore, fails the script.

Usage: mutations.py <build dir> <harness build dir> [--only=<name>,...] [--parallel=<n>] [--logs=<dir>] [--list]
<build dir> and <harness build dir> are those of test/run_all.sh, with Ninja as the generator and with all targets,
which it builds. --parallel is the number of the compilers and of the runs of S19 at the same time; the other tests hold the
steps of an instance and run one after another, so the machine must have nothing else to do. At the end the script
prints the table in the format of VERIFICATION.md.
"""
import argparse
import collections
import concurrent.futures
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SCHEMES = [os.path.join(ROOT, 'td', 'td', 'generate', 'scheme', name) for name in ('telegram_api.tl', 'mtproto_api.tl')]
CLIENT, MANAGER = 'telegram-bot-api/Client.cpp', 'telegram-bot-api/ClientManager.cpp'
UPDATES, MESSAGES = 'td/td/telegram/UpdatesManager.cpp', 'td/td/telegram/MessagesManager.cpp'
SESSION, DISPATCHER = 'td/td/telegram/net/Session.cpp', 'td/td/telegram/net/NetQueryDispatcher.cpp'

BUFFER = 'if (is_update_buffering_ && is_dropped_by_retirement(*result)) {'
WAIT = '  is_first_session_idle_ = false;\n  is_relay_clean_ = false;\n'

Mutation = collections.namedtuple('Mutation', ['name', 'release', 'change', 'file', 'old', 'new', 'test', 'arguments'])
MUTATIONS = [Mutation(*fields) for fields in [
    ('cut-keeps-updates', 'after v10.3.8', 'In the cut the old instance keeps every update, also those, which an answer '
     'needs (v10.3.1 to v10.3.8)', CLIENT, BUFFER,
     'if (is_update_buffering_ && result->get_id() != td_api::updateAuthorizationState::ID) {', 'order', ''),
    ('cut-keeps-nothing', 'after v10.3.8', 'It keeps no update, also none with QTS', CLIENT, BUFFER,
     'if (false && is_update_buffering_) {', 'order', ''),
    ('send-pending', 'after v10.3.8', '`process_pending_pts_updates` drops the answer to a repeated send', UPDATES,
     '''      td_->messages_manager_->skip_old_pending_pts_update(std::move(update.update), update.pts, update.pts, 0,
                                                          "process_pending_pts_updates");
''', '', 'wire', 'S19'),
    ('send-postponed', 'after v10.3.8', '`process_postponed_pts_updates` drops it', UPDATES,
     '''        td_->messages_manager_->skip_old_pending_pts_update(std::move(update_it->update), update_it->pts,
                                                            update_it->pts, 0, "process_postponed_pts_updates");
''', '', 'wire', 'S19'),
    ('send-all-pending', 'after v10.3.8', '`process_all_pending_pts_updates` applies it as a new update', UPDATES,
     '''      td_->messages_manager_->skip_old_pending_pts_update(std::move(update.update), update.pts, update.pts, 0,
                                                          "process_all_pending_pts_updates");
''', '      td_->messages_manager_->process_pts_update(std::move(update.update));\n', 'wire', 'S19'),
    ('send-cold-start', 'after v10.3.8', 'The answer to a text is dropped during the first `getDifference`', UPDATES,
     '''    if (update->get_id() == updateSentMessage::ID) {
      // td-patch 0005: the only answer''', '''    if (false) {
      // td-patch 0005: the only answer''', 'wire', 'S19'),
    ('send-first-of-channel', 'after v10.3.8', 'The answer is dropped, if it is the first update of a channel',
     MESSAGES, '  if (d == nullptr || pts_count > 0 || awaited_message_id.is_valid()) {',
     '  if (d == nullptr || pts_count > 0) {', 'wire', 'S19'),
    ('send-outside-of-difference', 'after v10.3.8', 'The channel difference drops a held answer, whose message it does '
     'not contain', MESSAGES, '(changed_message_ids.count(message_id) > 0 || !is_received_message(message_id))',
     '(changed_message_ids.count(message_id) > 0 || (false && !is_received_message(message_id)))', 'wire', 'S19'),
    ('send-difference-below', 'after v10.3.8', 'A channel difference, which ends below the PTS of the held answer, '
     'drops it', MESSAGES, 'if (success && update_pts - 10000 < pts && update_pts_count <= 1) {',
     'if (success && update_pts - 10000 < pts && update_pts_count == 1) {', 'wire', 'S19'),
    ('send-second-copy', 'after v10.3.8', 'A second held copy of the message is not told from the first one', MESSAGES,
     ' && awaited_messages.count(message_id) == 0 &&\n', ' &&\n', 'wire', 'S19'),
    ('send-known-message', 'after v10.3.8', 'A message, which the bot received as a new one, does not end its send',
     MESSAGES,
     '''          if (!td_->auth_manager_->is_bot()) {
            LOG(ERROR) << "New "''', '''          if (true) {
            LOG(ERROR) << "New "''', 'wire', 'S19'),
    ('send-not-logged', 'after v10.3.8', 'No line `Confirm the send of`', MESSAGES,
     '  if (pts_count != 0 || !message_full_id.get_message_id().is_server() ||',
     '  if (pts_count >= 0 || !message_full_id.get_message_id().is_server() ||', 'wire', 'S19'),
    ('old-update-fails-session', 'after v10.3.8', 'An update older than all remembered ones fails the session '
     '(v10.3.8)', SESSION, '''BufferSlice packet) {
  if (!can_continue()) {
    return false;''', '''BufferSlice packet) {
  if (true) {
    return false;''', 'server', 'old_updates'),
    ('poll-paused-by-wait', 'v10.3.8', '`getUpdates` is delayed, while the main session `#0` has queries (v10.3.6, '
     'v10.3.7)', MANAGER, '''      client_info->restart_state_ != ClientInfo::RestartState::Preparing &&
      (client_info->restart_state_ != ClientInfo::RestartState::Pausing ||''',
     '''      ((client_info->restart_state_ != ClientInfo::RestartState::Preparing &&
        client_info->restart_state_ != ClientInfo::RestartState::Pausing) ||''', 'server', 'slow_query'),
    ('busy-session-not-awaited', 'v10.3.8', 'The cut does not wait for the queries of the main session `#0`', CLIENT,
     WAIT, '  is_first_session_idle_ = true;\n  is_relay_clean_ = false;\n', 'server', 'slow_query cancel_wait'),
    ('relay-not-awaited', 'v10.3.8', 'The cut does not wait, until the relay of updates is clean', CLIENT, WAIT,
     '  is_first_session_idle_ = false;\n  is_relay_clean_ = true;\n', 'server', 'slow_query_gap'),
    ('renewal-not-noticed', 'v10.3.7', 'The key of a continued session is kept after its renewal', SESSION,
     '''void Session::update_live_session() {
  if (has_claim_) {''', '''void Session::update_live_session() {
  if (false) {''', 'continuation', 'W35'),
    ('late-repair-dropped', 'v10.3.7', 'The answer to a repair, which comes after the gap was closed, is dropped '
     '(vanilla TDLib)', UPDATES, '''  switch (difference_ptr->get_id()) {
    case telegram_api::updates_difference::ID: {
      auto difference = move_tl_object_as<telegram_api::updates_difference>(difference_ptr);
''', '''  if (is_obsolete) {
    return;
  }
  switch (difference_ptr->get_id()) {
    case telegram_api::updates_difference::ID: {
      auto difference = move_tl_object_as<telegram_api::updates_difference>(difference_ptr);
''', 'wire', 'S18'),
    ('repair-under-requested-pts', 'v10.3.7', 'The answer to a repair is applied under the requested PTS (vanilla '
     'TDLib)', UPDATES, 'update_pts, 1, Time::now(), Promise<Unit>(), "on_get_pts_update");',
     'pts, 1, Time::now(), Promise<Unit>(), "on_get_pts_update");', 'wire', 'S18'),
    ('session-reserved', 'v10.3.7', 'A bot with 2 main sessions leaves one to the next instance (v10.3.6)', DISPATCHER,
     '    min_count = 2;\n', '    min_count = 1;\n', 'server', 'two_sessions'),
    ('start-of-channel-ignored', 'v10.3.7', 'Every old update of a channel is dropped at a cold start (v10.3.6)',
     UPDATES, 'bool UpdatesManager::is_after_start(int32 date) const {\n',
     'bool UpdatesManager::is_after_start(int32 date) const {\n  return false;\n', 'wire', 'S17'),
    ('closed-connection-refusal', 'after v10.3.8', 'A continued session is given up after 3 closed connections within '
     '60 seconds (v10.3.5 to v10.3.8)', SESSION, '''    if (status.is_error()) {
      LOG(WARNING) << "Session connection with " ''', '''    static thread_local std::map<uint64, int> error_counts;
    if (status.is_error() && is_continued_ && !close_flag_ && Time::now() < continued_at_ + 60 &&
        ++error_counts[auth_data_.get_session_id()] >= 3) {
      LOG(WARNING) << "Give up continued session_id " << auth_data_.get_session_id() << " after 3 connection errors";
      on_session_failed(status.clone());
    }
    if (status.is_error()) {
      LOG(WARNING) << "Session connection with " ''', 'continuation', 'C14'),
    ('refusals-not-counted', 'after v10.3.8', 'A continued session is never given up, if the server refuses it',
     SESSION, '++refused_message_count_ >= 3', '++refused_message_count_ < 0', 'continuation', 'C16'),
    ('update-is-acceptance', 'after v10.3.8', 'An update counts as a proof that the server accepts the session',
     SESSION, '''  last_activity_timestamp_ = Time::now();
  continue_update(std::move(packet), 0);''', '''  last_activity_timestamp_ = Time::now();
  refused_message_count_ = 0;
  continue_update(std::move(packet), 0);''', 'continuation', 'C16'),
    ('pong-is-acceptance', 'after v10.3.8', 'A pong counts as a proof', SESSION, '  has_pong_ = true;  // td-patch 0008\n',
     '  has_pong_ = true;  // td-patch 0008\n  refused_message_count_ = 0;\n', 'continuation', 'C16'),
    ('old-answer-is-acceptance', 'after v10.3.8', 'An answer to a query of the closed Session counts as a proof',
     SESSION, '    if (is_continued_ && message_id <= continued_message_id_) {\n',
     '    if (is_continued_ && message_id <= continued_message_id_) {\n      refused_message_count_ = 0;\n',
     'continuation', 'C17'),
    ('acceptance-ignored', 'after v10.3.8', 'An answer to a query of the Session does not count as a proof', SESSION,
     '''  auth_data_.on_api_response();
  refused_message_count_ = 0;''', '''  auth_data_.on_api_response();
  refused_message_count_ += 0;''', 'continuation', 'C17'),
    ('error-is-no-acceptance', 'after v10.3.8', 'An error does not count as an answer', SESSION,
     '''    return;
  }

  refused_message_count_ = 0;''', '''    return;
  }

  refused_message_count_ += 0;''', 'continuation', 'C17'),
    ('sessions-not-continued', 'v10.3.5', 'The next instance does not continue the main sessions (v10.3.4)', CLIENT,
     '  return parameters_->tdlib_restart_hot_handover_ && parameters_->tdlib_restart_session_continuation_ &&',
     '  return false && parameters_->tdlib_restart_session_continuation_ &&', 'server', 'kinds'),
    ('chain-not-checked', 'v10.3.5', 'A chain of updates, which repeats a PTS and misses another one, is applied '
     '(vanilla TDLib)', UPDATES, '''const char *source) {
  // the updates are sorted by their last PTS; the chain is exact''', '''const char *source) {
  if (from_pts >= 0) {
    return true;
  }
  // the updates are sorted by their last PTS; the chain is exact''', 'wire', 'S13'),
    ('skipped-message-lost', 'v10.3.3', 'A message, which `getDifference` passed without returning it, is dropped '
     '(vanilla TDLib)', MESSAGES, '  if (skip_old_bot_message_update(update, new_pts, old_pts, false, source)) {',
     '  if (false && skip_old_bot_message_update(update, new_pts, old_pts, false, source)) {', 'wire', 'S11'),
]]

# the name in the table, the build directory (0: production, 1: harness) and the target of the program with the mutation
TESTS = {
    'order': ('`order_test.py`', 0, 'order-test-server'),
    'wire': ('`wire-test`', 1, 'wire-test'),
    'continuation': ('`continuation-test`', 1, 'continuation-test'),
    'server': ('`continuation_test.py`', 1, 'telegram-bot-api'),
}


def run(command, **kwargs):
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace',
                            check=False, **kwargs)
    return result.returncode, result.stdout


def commands_of(build_dir, target):
    """The commands of Ninja, which build the target from nothing; the last one links it."""
    code, output = run(['ninja', '-C', build_dir, '-t', 'commands', target])
    assert code == 0, output
    return [line for line in output.splitlines() if not line.startswith('ninja: ')]


class Program:
    """The program of a test, linked with one changed file."""

    def __init__(self, build_dir, target):
        self.build_dir = build_dir
        *self.compile_commands, self.link_command = commands_of(build_dir, target)
        self.output = re.search(r' -o (\S*%s)(?= )' % re.escape(target), self.link_command).group(1)

    def build(self, mutation, directory):
        """Returns the path of the program, or None and the error."""
        if mutation is None:
            return os.path.join(self.build_dir, self.output), ''
        name = os.path.basename(mutation.file)
        found = [command for command in self.compile_commands if re.search(
            r' -c \S*/%s( |$)' % re.escape(mutation.file), command)]
        assert len(found) == 1, (mutation.name, found)
        source = re.search(r' -c (\S+)', found[0]).group(1)
        old_object = re.search(r' -o (\S+)', found[0]).group(1)
        with open(source, encoding='utf-8') as f:
            text = f.read()
        if text.count(mutation.old) != 1:
            return None, 'the changed place is %d times in %s' % (text.count(mutation.old), source)
        with open(os.path.join(directory, name), 'w', encoding='utf-8') as f:
            f.write(text.replace(mutation.old, mutation.new))
        new_object = os.path.join(directory, name + '.o')
        command = re.sub(r' -M[TF] \S+| -MD', '', found[0])
        command = command.replace(' -c ' + source, ' -c ' + os.path.join(directory, name))
        code, output = run(command.replace(' -o ' + old_object, ' -o ' + new_object), shell=True, cwd=self.build_dir)
        if code != 0:
            return None, output
        program = os.path.join(directory, os.path.basename(self.output))
        link = self.link_command.replace(' -o ' + self.output, ' -o ' + program, 1)
        if ' %s ' % old_object in link:
            link = link.replace(' %s ' % old_object, ' %s ' % new_object)
        else:  # the linker takes the object of a static library only for a symbol, which nothing before it defines
            link = link.replace(' -o ' + program, ' %s -o %s' % (new_object, program), 1)
        code, output = run(link, shell=True, cwd=self.build_dir)
        return (program, '') if code == 0 else (None, output)


def get_command(test, arguments, program, directory, harness):
    environment = dict(os.environ, TMPDIR=directory)
    work = os.path.join(directory, 'work')
    if test == 'order':
        return [sys.executable, os.path.join(ROOT, 'test', 'handover', 'order', 'order_test.py'), program], environment
    if test == 'wire':
        return [program, work] + SCHEMES, dict(environment, WIRE_TEST_ONLY=arguments)
    if test == 'continuation':
        return [program, work] + SCHEMES + ['--only=' + arguments], environment
    programs = os.path.join(directory, 'programs')
    os.mkdir(programs)
    os.symlink(program, os.path.join(programs, 'telegram-bot-api'))
    for name in ('restart-test-fake-dc', 'librestart-test-hold-read.so'):
        os.symlink(os.path.join(harness, 'bot-api', name), os.path.join(programs, name))
    return [sys.executable, os.path.join(ROOT, 'test', 'restart', 'continuation_test.py'), programs,
            '--fail-if-skipped'] + arguments.split(), environment


def get_reason(output):
    """What the test says about its failure: the first line, which tells it."""
    for pattern in (r'(?m)^(.*(?:Check `.*? failed|FATAL).*)$', r'(?m)^\s*((?:\[\w+\] )?FAIL\b.*)$',
                    r'(?m)^(.*\bFAILED: .*)$', r'(?m)^(.*(?:fail|FAIL|Error).*)$'):
        match = re.search(pattern, output)
        if match is not None:
            return ' '.join(match.group(1).split())[:300]
    return ' '.join(output[-300:].split())


def main():
    parser = argparse.ArgumentParser(usage=__doc__.split('Usage: ', 1)[1])
    parser.add_argument('build_dir')
    parser.add_argument('harness_build_dir')
    parser.add_argument('--only', default='')
    parser.add_argument('--parallel', type=int, default=3)
    parser.add_argument('--logs')
    parser.add_argument('--list', action='store_true')
    args = parser.parse_args()
    names = [name for name in args.only.split(',') if name]
    mutations = [mutation for mutation in MUTATIONS if not names or mutation.name in names]
    assert len(mutations) == len(names or MUTATIONS), 'unknown mutation'
    if args.list:
        for mutation in mutations:
            print('%-28s %-13s %s; %s %s' % (mutation.name, mutation.release, mutation.change, TESTS[mutation.test][0],
                                            mutation.arguments))
        return 0
    build_dirs = [os.path.abspath(args.build_dir), os.path.abspath(args.harness_build_dir)]
    programs = {test: Program(build_dirs[index], target) for test, (_, index, target) in TESTS.items()}
    logs = os.path.abspath(args.logs) if args.logs else tempfile.mkdtemp(prefix='telegram-bot-api-mutations-')
    os.makedirs(logs, exist_ok=True)
    work = tempfile.mkdtemp(prefix='telegram-bot-api-mutations-work-')
    # (mutation or None, test, arguments, name)
    jobs = [(None, test, arguments, ('without a mutation: %s %s' % (TESTS[test][0], arguments)).strip())
            for test, arguments in sorted({(mutation.test, mutation.arguments) for mutation in mutations})]
    jobs += [(mutation, mutation.test, mutation.arguments, mutation.name) for mutation in mutations]
    built, is_right = {}, {}

    def get_directory(job):
        return os.path.join(work, str(jobs.index(job)))

    def build(job):
        os.mkdir(get_directory(job))
        built[job], error = programs[job[1]].build(job[0], get_directory(job))
        if built[job] is None:
            print('FAIL: %s: not built: %s' % (job[3], error[-1500:]), flush=True)

    def check(job):
        mutation, test, arguments, name = job
        if built[job] is None:
            is_right[job] = False
            return
        command, environment = get_command(test, arguments, built[job], get_directory(job), build_dirs[1])
        start = time.time()
        code, output = run(command, env=environment, cwd=ROOT)
        shutil.rmtree(get_directory(job), ignore_errors=True)
        with open(os.path.join(logs, re.sub(r'\W+', '-', name) + '.txt'), 'w', encoding='utf-8') as f:
            f.write('%s\n%s\nexit code %d\n' % (shlex.join(command), output, code))
        is_right[job] = (code == 0) == (mutation is None)
        text = 'passes' if code == 0 else 'fails: ' + get_reason(output)
        print('%s: %s: %s %s, %.0f s' % ('ok' if is_right[job] else 'FAIL', name, 'it' if mutation is None else
                                         'the test', text, time.time() - start), flush=True)

    try:
        with concurrent.futures.ThreadPoolExecutor(args.parallel) as executor:
            list(executor.map(build, jobs))
            list(executor.map(check, [job for job in jobs if job[2] == 'S19']))
        for job in jobs:
            if job[2] != 'S19':
                check(job)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print('\n| Fixed in | What is taken back | Killed by |\n|---|---|---|')
    for job in jobs:
        mutation = job[0]
        if mutation is not None:
            print('| %s | %s (`%s`) | %s |' % (mutation.release, mutation.change, mutation.name, (
                TESTS[mutation.test][0] + ' ' + mutation.arguments).strip() if is_right[job] else 'nothing'))
    is_ok = all(is_right.values())
    print('\n%s: %d of %d mutations are found%s; the logs are in %s' % (
        'ALL OK' if is_ok else 'FAILED', sum(is_right[job] for job in jobs if job[0] is not None), len(mutations),
        '' if all(is_right[job] for job in jobs if job[0] is None) else ', but a test fails without a mutation', logs))
    return 0 if is_ok else 1


if __name__ == '__main__':
    sys.exit(main())

#!/usr/bin/env python3
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""Checks that the documentation matches the source code: METRICS.md describes exactly the metrics, which are declared
by the server, and the documentation mentions only existing command line options. Also checks the sources of the tests
of hot handovers: no check asserts anything about elapsed time (report RC2, 6.1 and 6.8 p. 5); a test waits only for
facts, and a timeout only ends a test, which makes no progress.

The shell of the first line of every test script and of the entrypoint parses it (sh doesn't know what bash knows).

Usage: python3 test/test_docs.py
"""
import io
import os
import re
import subprocess
import tokenize
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DOCS = ['README.md', 'RESTARTS.md', 'METRICS.md', 'VERIFICATION.md', os.path.join('td-patches', 'README.md')]


def read(path):
    with open(os.path.join(ROOT, path)) as f:
        return f.read()


class DocsTest(unittest.TestCase):
    def test_metrics_are_documented(self):
        declared = set()
        for source in ['BotMetrics.cpp', 'ClientManagerMetrics.cpp']:
            declared |= set(re.findall(r'declare\("(tgbotapi_\w+)"', read(os.path.join('telegram-bot-api', source))))
        self.assertGreater(len(declared), 50)
        # histogram samples are documented by their family names
        documented = {re.sub(r'_(bucket|sum|count)$', '', name) if name not in declared else name
                      for name in re.findall(r'\b(tgbotapi_\w+)', read('METRICS.md'))}
        self.assertEqual(declared - documented, set(), 'undocumented metrics')
        self.assertEqual(documented - declared, set(), 'documented metrics, which do not exist')

    def test_documented_options_exist(self):
        # options of the server and of the verification tools, and words used in instructions for git, cmake and patch
        options = set(re.findall(r'"([a-z][a-z0-9-]+)"', read(os.path.join('telegram-bot-api', 'telegram-bot-api.cpp'))))
        # only options parsed by the tools, so that a literal of a server option in a test doesn't hide a stale document
        for tool in ['verify/latency_ab.py', 'verify/verify_memory_accuracy.py', 'test_docker.py',
                     'handover/model/model_check.py', 'handover/model/handover_model.py',
                     'handover/order/order_test.py', 'restart/world.py']:
            options |= set(re.findall(r"add_argument\('--([a-z][a-z0-9-]+)'", read(os.path.join('test', tool))))
        options |= {'server-arg'}  # option of test/restart/restart_test.py
        # options of restart-test-fake-dc (test/restart/fake_dc.cpp) and of test/restart/continuation_test.py
        options |= {'handover', 'without-continuation'}
        # options of continuation-test (handover/continuation_test.cpp)
        options |= {'only', 'day-seeds', 'day-hours', 'day-drop-own-key', 'day-old-share'}
        options |= {'recursive', 'build', 'target', 'git', 'dry-run'}  # 'diff --git' is a header of patches
        options |= {'name', 'stop-timeout', 'build-arg', 'env-file'}  # options of docker
        for doc in DOCS:
            for option in re.findall(r'(?<![\w-])--([a-z][a-z0-9-]+)', read(doc)):
                self.assertIn(option, options, '%s mentions unknown option --%s' % (doc, option))

    def test_documented_variables_exist(self):
        # docker/entrypoint.sh converts TELEGRAM_<NAME> to --<name> except for variables read by the server itself
        options = set(re.findall(r'"([a-z][a-z0-9-]+)"', read(os.path.join('telegram-bot-api', 'telegram-bot-api.cpp'))))
        for doc in DOCS + ['Dockerfile']:
            for name in re.findall(r'\bTELEGRAM_([A-Z0-9_]+)', read(doc)):
                if name not in ('API_ID', 'API_HASH') and not name.startswith('BOT_API_'):
                    self.assertIn(name.lower().replace('_', '-'), options, '%s mentions unknown TELEGRAM_%s' % (doc, name))


# the tests of hot handovers and of the switch, whose checks must not assert anything about elapsed time;
# restart_test.py tests usual restarts and the options of restarts, which are durations (drain timeout, cooldown,
# minimum uptime, interval), and the verification tools test/verify and handover/server_test.py measure pauses by
# design
TIME_FREE_TESTS = ['test/restart/hot_handover_test.py', 'test/restart/continuation_test.py',
                   'test/restart/repeated_message_test.py', 'test/handover/model/handover_model.py',
                   'test/handover/model/model_check.py', 'test/handover/model/key_model.py',
                   'test/handover/handover_test.cpp',
                   'test/handover/order/order_test.py', 'test/handover/order/stand.py',
                   'test/handover/relay_test.cpp', 'test/log_tag/log_tag_test.cpp', 'handover/wire_test.cpp',
                   'handover/continuation_test.cpp', 'handover/all_orders.h', 'handover/day_run.h',
                   'handover/closed_connections.h', 'handover/successor_key_test.cpp']
# a quantity of time in the code of a check: the clock, a latency, a duration, an age, a wait or a time of a line
TIME_QUANTITY = re.compile(r'time\.time\(\)|\bnow\(\)|\bline_time\(|\b\w*(latenc|elapsed|duration|uptime|_age\b|age_seconds|'
                           r'_times?\b|waited|route_seconds|seconds_before)\w*')
# an order comparison: of a time with a number, with an expression with a number, or with another time (an order of
# events by the times of their log lines instead of the order of the lines)
ORDER_COMPARISON = re.compile(r'(?<![<>=!-])(<=?|>=?)(?![=>])')
# C++: arithmetic on times (a difference or an offset of a time of the test t_<name>, of the time of a line or a message
# <x>.time, or of now()), and the time of a line or a message itself in a check (round 3 review, F1)
CPP_TIME_ARITHMETIC = re.compile(r'(\bt_\w+|\.time\b|\bnow\(\))\s*[-+]\s*[\w(.]|[\w)\]]\s*-\s*(\bt_\w+|[\w\[\]().]+\.time\b|\bnow\(\))')
CPP_LINE_TIME = re.compile(r'\.time\b')
# C++: the angle brackets of a template argument list (std::set<uint64>, static_cast<int>), which aren't comparisons
CPP_TEMPLATE = re.compile(r'<\s*[\w:]+(?:\s*,\s*[\w:]+)*\s*>')


# checks of values of time, which the server or TDLib reports, not of elapsed time: a relation of two durations, which
# the server exports at one request, the validity of a temporary key, and the rate limit of a log line of td-patch 0005;
# each with the reason
TIME_DATA_CHECKS = {
    ('test/restart/hot_handover_test.py', 'retired_age'):
        'the uptime of the new instance, created after the switch, is at most the age of the old one at one request',
    ('handover/successor_key_test.cpp', 'expires_at()'): 'a temporary key is bound for a day',
    ('handover/wire_test.cpp', 'spaced'):
        'td-patch 0005 logs its summary of skipped updates at most every 10 seconds, a rate limit of a log line by '
        'design, not a transition of a hot handover: the check measures the spacing of its lines',
    ('handover/day_run.h', 'phase_start_'): 'the safety net of a phase of a handover, which never ends',
}


def time_names(source):
    """Returns the names, to which a Python source assigns the clock, so that a check of a value derived from the clock
    is found too."""
    return set(re.findall(r'\b(\w+)(?:\[[^\]\n]*\])?\s*=[^=\n][^\n]*\btime\.time\(\)', source))


def cpp_time_names(source):
    """Returns the names, to which a C++ source assigns arithmetic on times (a duration, or a value derived from one), so
    that a check of a value derived from times is found too: name -> whether the value compares it by its order already
    (a condition on time, which a check can use without a comparison of its own)."""
    code = re.sub(r'//[^\n]*', '', re.sub(r'"(\\.|[^"\\\n])*"', '""', source))
    names = {}
    while True:
        found = {}
        for name, value in re.findall(r'\b(\w+)\s*(?:[-+&|]?=)(?!=)([^;{}]*);', code):
            derived = [n for n in names if re.search(r'\b%s\b' % re.escape(n), value)]
            if CPP_TIME_ARITHMETIC.search(value) or derived:
                found[name] = found.get(name, False) or bool(ORDER_COMPARISON.search(CPP_TEMPLATE.sub('', value))) or \
                    any(names[n] for n in derived)
        if all(names.get(name) == is_condition for name, is_condition in found.items()):
            return names
        for name, is_condition in found.items():
            names[name] = names.get(name, False) or is_condition


def asserts_time(code, names=(), cpp=False):
    """Whether the code of a check compares a quantity of time by its order."""
    has_time = TIME_QUANTITY.search(code) or any(re.search(r'\b%s\b' % re.escape(name), code) for name in names)
    if cpp:
        if any(names[name] and re.search(r'\b%s\b' % re.escape(name), code) for name in names):
            return True
        has_time = has_time or CPP_TIME_ARITHMETIC.search(code) or CPP_LINE_TIME.search(code)
        code = CPP_TEMPLATE.sub('', code)
    return bool(has_time and ORDER_COMPARISON.search(code))


def python_checks(source):
    """Returns (line, code) of the assert statements and check() calls of a Python source without strings and
    comments."""
    tokens = list(tokenize.generate_tokens(io.StringIO(source).readline))
    result = []
    i = 0
    while i < len(tokens):
        token = tokens[i]
        k = i - 1
        while k >= 0 and tokens[k].type in (tokenize.NL, tokenize.COMMENT):
            k -= 1
        is_start = token.type == tokenize.NAME and (k < 0 or tokens[k].type in (
            tokenize.NEWLINE, tokenize.INDENT, tokenize.DEDENT)) and (token.string == 'assert' or (
                token.string in ('check', 'fix') and i + 1 < len(tokens) and tokens[i + 1].string == '('))
        if not is_start:
            i += 1
            continue
        depth = 0
        parts = []
        j = i
        while j < len(tokens) and not (tokens[j].type == tokenize.NEWLINE and depth == 0):
            if tokens[j].string in '([{' and tokens[j].type == tokenize.OP:
                depth += 1
            elif tokens[j].string in ')]}' and tokens[j].type == tokenize.OP:
                depth -= 1
            if tokens[j].type not in (tokenize.STRING, tokenize.COMMENT, tokenize.NL):
                parts.append(tokens[j].string)
            j += 1
        result.append((token.start[0], ' '.join(parts)))
        i = j
    return result


def cpp_checks(source):
    """Returns (line, code) of the check(), CHECK_TEST() and fix() calls of a C++ source without strings and
    comments, and of the conditions of its violation() calls."""
    code = re.sub(r'//[^\n]*', '', re.sub(r'"(\\.|[^"\\\n])*"', '""', source))
    result = []
    for match in re.finditer(r'\b(check|CHECK_TEST|fix|baseline|patch|today|cont)\(', code):
        depth = 0
        end = match.end() - 1
        while end < len(code):
            if code[end] == '(':
                depth += 1
            elif code[end] == ')':
                depth -= 1
                if depth == 0:
                    break
            end += 1
        result.append((code.count('\n', 0, match.start()) + 1, code[match.start():end + 1]))
    for match in re.finditer(r'\bif (\([^{}]*\)) \{\s*(?:return )?violation\(', code):
        result.append((code.count('\n', 0, match.start()) + 1, match.group(1)))
    return result


class TestSourcesTest(unittest.TestCase):
    def test_scripts_parse(self):
        for path in ['test/run_all.sh', 'test/handover/guard_check.sh', 'handover/run_tests.sh', 'docker/entrypoint.sh']:
            shell = read(path).split('\n', 1)[0][2:].split()
            result = subprocess.run(shell + ['-n', os.path.join(ROOT, path)], capture_output=True, text=True)
            self.assertEqual((result.returncode, result.stderr), (0, ''), path)

    def test_no_time_assertions(self):
        found = []
        for path in TIME_FREE_TESTS:
            source = read(path)
            checks = python_checks(source) if path.endswith('.py') else cpp_checks(source)
            cpp = not path.endswith('.py')
            names = cpp_time_names(source) if cpp else time_names(source)
            self.assertTrue(checks or 'model' in path, path)
            for line, code in checks:
                if asserts_time(code, names, cpp) and not any(path == p and part in code
                                                              for p, part in TIME_DATA_CHECKS):
                    found.append('%s:%d: %s' % (path, line, ' '.join(code.split())[:150]))
        self.assertEqual(found, [], 'checks, which assert something about elapsed time')

    def test_time_check_finds_time_assertions(self):
        # the check itself: a time assertion is found, an ordering of facts and a count aren't
        def found(source, cpp=False):
            checks = cpp_checks(source) if cpp else python_checks(source)
            names = cpp_time_names(source) if cpp else time_names(source)
            return any(asserts_time(c, names, cpp) for _, c in checks)

        self.assertTrue(found('assert result["ok"] and 2.5 < latency < 4.5, latency\n'))
        self.assertTrue(found('assert time.time() - start_time < 15\n'))
        self.assertTrue(found('check(\'P\', now() - t0 < 1.5, "fast");', True))
        # the forms of stage 4, which its check missed: a time compared with an expression with a number, a wait, a
        # list of times, a value assigned from the clock, and an order of events by the times of their lines
        self.assertTrue(found('assert max(sent) < line_time(route) - 0.2, "late"\n'))
        self.assertTrue(found('assert 4.9 < waited < 6, waited\n'))
        self.assertTrue(found('assert max(server.cut_times()) < 1.0\n'))
        self.assertTrue(found('sent[i] = time.time()\nassert max(sent) < limit\n'))
        self.assertTrue(found('assert line_time(a) <= line_time(b) and count == 2, "a < 1 second"\n'))
        self.assertFalse(found('assert lines.index(a) < lines.index(b) and count == 2, "a < 1 second"\n'))
        self.assertFalse(found('assert result == [1, 2] and len(x) >= 3, "within 2 seconds < 3"\n'))
        self.assertFalse(found('check(\'P\', count(a, 5) == 1, "within 2 seconds < 3");', True))
        # the C++ forms of round 3 (review F1): a difference of times of the test, of times of lines, a window around a
        # time, a value derived from times, and the time of a line in an order; a time of the test as the start of a
        # selection, a template and a duration in a message aren't assertions
        self.assertTrue(found('fix(renewed && t_renewed - t_close < 10, "C9b");', True))
        self.assertTrue(found('spaced &= i == 0 || x[i].time - x[i - 1].time >= 9.95;\ncheck(\'P\', spaced, "s");', True))
        self.assertTrue(found('check(\'B\', count_log(log, {"Start"}, t_ready - 15, t_ready + 3) >= 1, "3 s");', True))
        self.assertTrue(found('double after = m.time - t_clear;\ncheck(\'P\', drops >= 1 && after < 6.0, "6 s");', True))
        self.assertTrue(found('check(\'P\', summaries.size() == 2 && summaries[1].time >= t_close, "after");', True))
        self.assertFalse(found('fix(sessions(K2, t_close) == std::set<uint64>{S2} && events(S2, t_b).size() >= 1, "");',
                               True))
        self.assertFalse(found('fix(ok, "renewed " + td::to_string(static_cast<int>(t_renewed - t_close)) + " s");', True))


if __name__ == '__main__':
    unittest.main()

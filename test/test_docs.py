#!/usr/bin/env python3
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""Checks that the documentation matches the source code: METRICS.md describes exactly the metrics, which are declared
by the server, and the documentation mentions only existing command line options. Also checks the sources of the tests
of hot handovers: no check asserts anything about elapsed time (report RC2, 6.1 and 6.8 p. 5); a test waits only for
facts, and a timeout only ends a test, which makes no progress.

Usage: python3 test/test_docs.py
"""
import io
import os
import re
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
                     'handover/model/model_check.py']:
            options |= set(re.findall(r"add_argument\('--([a-z][a-z0-9-]+)'", read(os.path.join('test', tool))))
        options |= {'server-arg'}  # option of test/restart/restart_test.py
        # options of restart-test-fake-dc (test/restart/fake_dc.cpp) and of test/restart/continuation_test.py
        options |= {'handover', 'without-continuation'}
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
                   'test/handover/model/model_check.py', 'test/handover/handover_test.cpp',
                   'test/handover/relay_test.cpp', 'test/log_tag/log_tag_test.cpp', 'handover/wire_test.cpp',
                   'handover/continuation_test.cpp', 'handover/successor_key_test.cpp']
# a quantity of time in the code of a check: the clock, a latency, a duration, an age or a time of a line
TIME_QUANTITY = re.compile(r'time\.time\(\)|\bnow\(\)|\b\w*(latenc|elapsed|duration|uptime|_age\b|age_seconds|_time\b|'
                           r'route_seconds|seconds_before)\w*')
# a comparison with a number
NUMBER_COMPARISON = re.compile(r'(<=?|>=?)\s*-?\d+(\.\d+)?(e-?\d+)?\b|\b\d+(\.\d+)?\s*(<=?|>=?)(?!=)')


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
    comments."""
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
    return result


class TestSourcesTest(unittest.TestCase):
    def test_no_time_assertions(self):
        found = []
        for path in TIME_FREE_TESTS:
            source = read(path)
            checks = python_checks(source) if path.endswith('.py') else cpp_checks(source)
            self.assertTrue(checks or 'model' in path, path)
            for line, code in checks:
                if TIME_QUANTITY.search(code) and NUMBER_COMPARISON.search(code):
                    found.append('%s:%d: %s' % (path, line, ' '.join(code.split())[:150]))
        self.assertEqual(found, [], 'checks, which assert something about elapsed time')

    def test_time_check_finds_time_assertions(self):
        # the check itself: a time assertion is found, an ordering of facts and a count aren't
        self.assertTrue(any(TIME_QUANTITY.search(c) and NUMBER_COMPARISON.search(c) for _, c in python_checks(
            'assert result["ok"] and 2.5 < latency < 4.5, latency\n')))
        self.assertTrue(any(TIME_QUANTITY.search(c) and NUMBER_COMPARISON.search(c) for _, c in python_checks(
            'assert time.time() - start_time < 15\n')))
        self.assertTrue(any(TIME_QUANTITY.search(c) and NUMBER_COMPARISON.search(c) for _, c in cpp_checks(
            'check(\'P\', now() - t0 < 1.5, "fast");')))
        self.assertFalse(any(TIME_QUANTITY.search(c) and NUMBER_COMPARISON.search(c) for _, c in python_checks(
            'assert line_time(a) <= line_time(b) and count == 2, "a < 1 second"\n')))
        self.assertFalse(any(TIME_QUANTITY.search(c) and NUMBER_COMPARISON.search(c) for _, c in cpp_checks(
            'check(\'P\', count(a, 5) == 1, "within 2 seconds < 3");')))


if __name__ == '__main__':
    unittest.main()

#!/usr/bin/env python3
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""Checks the switch of a hot handover on the exhaustive model (handover_model.py): every interleaving of the events,
no time. Exits with a non-zero code if a criterion fails:

  1. RC2 (with the corrections of the report, 4.12): no loss, no duplicate, no deadlock and no rollback of an edit by
     one instance on every set, with the getDifference of TDLib atomic and non-atomic; the documented exceptions K1, K3 and K5
     are listed in KNOWN and reported with their numbers; also when B can't continue a session of A and opens a new one
     (REPLACED_SETS); an update without an identifier in a container with a seq, created in the switch and routed to two
     sessions, is delivered once; in the sets with a PTS gap and an update in a container with a seq (GAP_SEQ_SETS) a
     loss is allowed only as the race of vanilla TDLib in normal work: dropped as old after a getDifference of TDLib's
     own outside of the switch (<item>@gap), never after one, which RC2 forced or which ended in the switch
     (<item>@rc2), and only in the final states of GAP_SEQ_LOSSES;
  2. the state x event matrix (report, 6.4, refined): no impossible cell is visited and every required effect is;
  3. v10.3.5 and v10.3.5 with ideal events instead of its timers lose updates (regression documentation);
  4. every mutation of RC2 is killed: a loss or a duplicate, which RC2 doesn't show in the same set, a deadlock, a
     rollback by one instance, a visited impossible cell, or more deliveries of a dual-routed update than RC2 gives; a
     mutation, which the model shows harmless, is in SURVIVORS with the reason;
  5. the variants are reported against their expectations;
  6. the temporary keys of the main sessions (key_model.py): in every order of the renewals of the keys and of the steps of
     a handover auth.dropTempAuthKeys drops every key, which went out of use, with the first request after it, and never a
     key in use or one, which a session of the next instance is still going to continue; the code of v10.3.6 and every
     other mutation fail in the way named in KEY_MUTATIONS.

The default bounded configuration runs in about 15 minutes; --full adds the sets of three updates and three sessions of A
and needs about 18 hours of processor time and 7 GB with 4 jobs: with --results every finished configuration is appended
to a file, and a run, which was interrupted or killed, continues with the missing ones. No check depends on time: the
model has no clock.

Usage: python3 test/handover/model/model_check.py [--full] [--jobs N] [--results FILE] [--json FILE] [--examples] [--keys]
--keys runs only section 6, in seconds.
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import handover_model as hm  # noqa: E402
import key_model as km  # noqa: E402

# the fault, by which each mutation of key_model.py must be killed
KEY_MUTATIONS = {
    'v10_3_6': 'lost',
    'claimed_key_unprotected': 'dropped',
    'renewal_not_noticed': 'kept',
    'unneeded_records_kept': 'final',
    'successor_record_kept': 'final',
    'records_not_awaited': 'forgotten',
    'waiting_records_dropped': 'forgotten',
    'no_request_in_handover': 'idle',
    'other_instance_ignored': 'dropped',
    'request_not_postponed': 'final',
    'unregistered_forgotten': 'idle',
}

# sets of updates: (items, options)
BOUNDED_SETS = [
    ('m1,c1', {}),
    ('m1,u1', {}),
    ('m1,m2', {}),
    ('m1,e1', {}),
    ('m1,q1', {}),
    ('ch1,m1', {}),
    ('m1,cs1', {}),
    ('u1,m1', {'duprouting': True}),
    ('m1,us1', {'duprouting': True}),
    ('us1', {'duprouting': True, 'sessions': 3}),
    ('ch1,ch2,m1', {}),
    ('m1,c1', {'bfail': True}),
    ('m1,q1', {'bfail': True}),
    ('m1,r1', {}),
    ('m1,r1', {'nolifetime': True}),
    ('r1,m1', {}),
]
FULL_SETS = BOUNDED_SETS + [
    ('m1,m2,c1', {}),
    ('m1,m2,m3', {}),
    ('m1,m2,c1', {'sessions': 3}),
    ('m1,e1,c1', {}),
    ('m1,e1,m2', {}),
    ('m1,q1,q2', {}),
    ('m1,m2,u1', {'duprouting': True}),
    ('m1,m2,c1', {'bfail': True}),
    ('m1,r1,m2', {}),
    ('m1,r1,m2', {'nolifetime': True}),
    ('m1,e1,m2', {'bfail': True}),
]
# one session of A, which B can't continue: not handed over, because it failed at the close of A, or refused by the server
# (also #0); B opens a new one in its place, which continues nothing (F4 of the review of round 3)
REPLACED_SETS = [
    ('cs1', {'sessions': 3, 'replaced': True}),
    ('us1', {'sessions': 3, 'duprouting': True, 'replaced': True}),
    ('m1,cs1', {'replaced': True}),
    ('m1,us1', {'duprouting': True, 'replaced': True}),
]
# a PTS gap (m2 before m1) and an update in a container with a seq, which the getDifference for the gap passes (N1 of the
# final verification): any loss after a getDifference, which RC2 forced or which ended in the switch, fails; the other
# losses are the race of vanilla TDLib in normal work (README.md), and are reported
GAP_SEQ_SETS = [
    ('m1,m2,cs1', {'attribute': True}),
    ('m1,m2,us1', {'duprouting': True, 'attribute': True}),
]
# the losses of GAP_SEQ_SETS by the atomicity of getDifference: exactly these final states (README.md), so that a change,
# which makes the race lose an update in more final states, fails too (review of round 3, F3)
GAP_SEQ_LOSSES = {
    ('m1,m2,cs1', True): {'cs1@gap': 44},
    ('m1,m2,cs1', False): {'cs1@gap': 67},
    ('m1,m2,us1', True): {'us1@gap': 74},
    ('m1,m2,us1', False): {'us1@gap': 101},
}
# the mutations and the variants of I6 run on REPLACED_SETS and on the first of GAP_SEQ_SETS too (non-atomic
# getDifference)
I6_MUTATIONS = ('oldseq_dropped', 'oldseq_unrestricted', 'i6_limit_at_continuation', 'i6_received_again',
                'i6_only_continued_sessions', 'i6_new_session_ignored', 'i6_ends_during_relay',
                'i6_passed_in_scope_only')
I6_VARIANTS = ('i6_always', 'getdifference_repeated')
I6_SETS = REPLACED_SETS + GAP_SEQ_SETS[:1]
# the comparison of the strict clean point with its relaxation of 4.12 p. 2: A may get updatesTooLong in Pausing
CLEAN_SETS_BOUNDED = [('m1,m2', {'toolong': True}), ('m1,c1', {'toolong': True})]
CLEAN_SETS_FULL = CLEAN_SETS_BOUNDED + [('m1,m2,c1', {'toolong': True})]

# documented exceptions of RC2, which the model shows; each is an open issue of the design (README.md)
KNOWN = {
    'K1': 'an edit delivered by one instance before the other delivers its message as new: an older version after a '
          'newer one across the instances (both deliver in the overlap; v10.3.5 too); P18 (variant a_relay_only) '
          'does not remove it and loses updates from the results of requests of A',
    'K3': 'an update without an identifier routed to two sessions (R4) is delivered up to 3 times (seq 0); in a '
          'container with a seq up to 2 times, only if A received one of the copies before the guard and the relay '
          'started and B got the other one; v10.3.5 gives the same maxima',
    'K5': 'the lifetime of A, a logged emergency transition, closes A while it holds an update from the result of its '
          'own request in a gap: no push carried it, so the relay has no copy, and getDifference of B may omit it; the '
          'sets with nolifetime prove that the gate itself loses nothing',
}
# fixed in step 3 (README.md): K2 by the copies of the successor (mutation bfail_seeded_no_relay), K4 by the always-on
# queued bit (mutation queued_bit_common_only)
RESIDUE_MAX = {'u': 3, 'us': 2}

SURVIVORS = {
    'relay_not_fifo': 'B orders relay copies by PTS, QTS and seq, and decides skipped ones by identity (I5), so the '
                      'order of the journal changes no delivery; the order between an edit and its message is not '
                      'kept in the overlap by any path (K1)',
}

# mutations, which must be killed by a wrong delivery (a loss or a duplicate), not only by the matrix
MUST_KILL_BY_DELIVERY = {
    's_rule_successor': 'loss',  # 4.12 p. 1
    'guard_from_commit': 'duplicate',
    'no_seed': 'duplicate',  # P1
    'no_relay': 'loss',
    'no_clean': 'loss',
    'orphan0': 'loss',
    'queued_bit_common_only': 'duplicate',  # K4
    'bfail_seeded_no_relay': 'loss',  # K2
    'gate_ignores_held': 'loss',  # K5
    'markers_ignored': 'loss',  # I4 (a), TM22
    'successor_saves_state': 'loss',  # 4.8 rows 5 and 6: the second attempt starts from the cut state
    'journal_erased_at_close': 'loss',  # 4.8 row 6: the journal is kept for the second attempt
    'i6_limit_at_continuation': 'loss',  # I6: the limit is the seq of a getDifference after the continuation
    'i6_received_again': 'duplicate',  # I6, P8: B1 of the final verification
    'i6_only_continued_sessions': 'loss',  # F4 of the review of round 3
    'i6_new_session_ignored': 'loss',
    'i6_ends_during_relay': 'loss',
    'i6_passed_in_scope_only': 'loss',
}

EXPECTED_VARIANTS = {
    'i6_vanilla_in_normal': 'loses an update of a container with a seq, which is in flight when B becomes normal',
    'content_keys_kept': 'still delivers a dual-routed update without an identifier more than once (5.3 is no fix)',
    'newest_version_guard': 'removes the rollbacks of K1, but loses the message, whose edit was delivered first',
    'bfail_unseeded': 'loses an update, which a failed B received, acknowledged and did not handle: the server does not '
                      'send it again, and getDifference may omit it (why K2 is fixed by the copies of B instead)',
    'clean_ignores_getdifference': 'the relaxation of 4.12 p. 2, which the code used before stage 5 (the clean point '
                                   'and the gate do not wait for a running getDifference): the same reachable states '
                                   'as the strict clean point, the rule of the code, with updatesTooLong in the '
                                   'pause, and on every set no loss except K5, no duplicate',
    'a_relay_only': 'keeps the rollbacks of K1 and loses an update from the result of a request of A after the commit '
                    '(why P18 is not adopted)',
    'i6_always': 'no loss of an update in a container with a seq at all, also not by the race of vanilla TDLib in normal '
                 'work, and no other duplicate than RC2: a deferred option (README.md)',
    'getdifference_repeated': 'the repetition of the fix of B1 loses and duplicates nothing more or less than RC2: the '
                              'identity of a container made it needless',
}
VARIANT_RUNS = ('i6_vanilla_in_normal', 'content_keys_kept', 'newest_version_guard', 'bfail_unseeded', 'a_relay_only',
                'clean_ignores_getdifference') + I6_VARIANTS


def T(opts):
    return tuple(sorted(opts.items()))


def normal_b_repeats(res):
    """The deliveries of a dual-routed update in a container with a seq, created in the normal phase of B (A closed, B
    normal), above one: vanilla TDLib drops the second copy by its old seq (P8), and so does B, because it received the
    first one."""
    return {k: v for k, v in res['residue'].items() if k.startswith('us') and k.endswith(' normal-BB') and v > 1}


def switch_repeats(res):
    """The same for one created in the switch, routed to any sessions: B or A received the first copy (I6), or the guard
    drops it."""
    return {k: v for k, v in res['residue'].items() if k.startswith('us') and ' switch-' in k and v > 1}


def with_i6_sets(name, sets):
    return sets + (I6_SETS if name in I6_MUTATIONS + I6_VARIANTS else [])


def run_job(job, paths=False):
    design, items, muts, variants, atomic, opts = job
    opts = dict(opts)
    model = hm.Model(items.split(','), design, muts, variants, atomic, opts.get('sessions', 2),
                     opts.get('duprouting', False), opts.get('bfail', False), opts.get('toolong', False),
                     not opts.get('nolifetime', False), opts.get('attribute', False), opts.get('replaced', False))
    started = time.time()
    r = model.run(paths=paths)
    residue = {}
    for (item, cls, count), (finals, _) in r['residue'].items():
        kind = item.rstrip('0123456789')
        key = '%s %s' % (item, cls)
        residue[key] = max(residue.get(key, 0), count)
        residue['max ' + kind] = max(residue.get('max ' + kind, 0), count)
    first = None
    for name in ('lost', 'dup'):
        for k, v in sorted(r[name].items()):
            if paths and first is None and v[1]:
                first = '%s %s: %s' % (name, '+'.join(k), ' | '.join(v[1][0]))
    for name in ('rollback', 'rollback_cross', 'deadlocks'):
        if paths and first is None and r[name]:
            first = '%s: %s' % (name, ' | '.join(r[name][0]))
    violations, _ = hm.check_cells(model.cov, need_required=False)
    return dict(
        job=job, seconds=round(time.time() - started, 1), states=r['states'], finals=r['terminals'],
        emergency=r['emergency'], deadlocks=len(r['deadlocks']),
        lost={'+'.join(k): v[0] for k, v in r['lost'].items()}, dup={'+'.join(k): v[0] for k, v in r['dup'].items()},
        rollback_self=r.get('rollbacks', 0), rollback_cross=r.get('rollbacks_cross', 0), residue=residue,
        cells={'|'.join(k): sorted(v) for k, v in model.cov.items()}, violations=violations if design == 'rc2' else [],
        example=first)


def model_hash():
    """The model, which gave a result: results of another model are never reused."""
    with open(hm.__file__, 'rb') as f:
        return hashlib.sha256(f.read()).hexdigest()


def load_results(path, version, paths):
    """The results of the finished configurations in the file of --results, by the label of the configuration."""
    results = {}
    if path and os.path.exists(path):
        with open(path) as f:
            for line in f:
                try:
                    r = json.loads(line)
                except ValueError:
                    continue  # an empty line, or a part of a line of a killed run
                if r['model'] == version and (r['paths'] or not paths):
                    results[r['label']] = r['result']
    return results


def run_jobs(jobs, args):
    """The results of the jobs in their order. A worker killed, for example for lack of memory, breaks the pool and fails
    the check instead of hanging it; the results in the file of --results stay."""
    version = model_hash()
    results = load_results(args.results, version, args.examples)
    missing = [job for job in jobs if label(job) not in results]
    if args.results:
        print('%d configurations, %d of them finished before' % (len(jobs), len(jobs) - len(missing)), flush=True)
    with concurrent.futures.ProcessPoolExecutor(max_workers=args.jobs) as executor:
        for future in concurrent.futures.as_completed([executor.submit(run_job, job, args.examples) for job in missing]):
            res = future.result()
            results[label(res['job'])] = res
            if args.results:
                with open(args.results, 'a') as f:
                    # a new line first: a killed run may have left a part of a line
                    f.write('\n' + json.dumps(dict(model=version, paths=args.examples, label=label(res['job']),
                                                   result=res)))
    return [dict(results[label(job)], job=job) for job in jobs]


def label(job):
    design, items, muts, variants, atomic, opts = job
    opts = dict(opts)
    parts = [design + ''.join('+' + m for m in muts) + ''.join('+' + v for v in variants), '{%s}' % items,
             'atomic' if atomic else 'non-atomic']
    parts += ['%s=%s' % (k, v) for k, v in sorted(opts.items())]
    return ' '.join(parts)


def outcome(res):
    out = []
    if res['lost']:
        out.append('loss ' + ', '.join('%s in %d' % kv for kv in sorted(res['lost'].items())))
    if res['dup']:
        out.append('duplicate ' + ', '.join('%s in %d' % kv for kv in sorted(res['dup'].items())))
    if res['deadlocks']:
        out.append('%d deadlocks' % res['deadlocks'])
    if res['rollback_self']:
        out.append('rollback by one instance in %d' % res['rollback_self'])
    if res['rollback_cross']:
        out.append('rollback across instances in %d' % res['rollback_cross'])
    if res['violations']:
        out.append('%d matrix violations' % len(res['violations']))
    maxima = {k: v for k, v in res['residue'].items() if k.startswith('max ')}
    if maxima:
        out.append('dual routing ' + ', '.join('%s=%d' % kv for kv in sorted(maxima.items())))
    return '; '.join(out) or 'exactly once'


def numbers(res):
    return 'states %d, finals %d%s' % (res['states'], res['finals'],
                                       ', emergency %d' % res['emergency'] if res['emergency'] else '')


def check_keys(args, fail):
    """Section 6: every set of key_model.py without faults, every mutation killed by its fault."""
    print('=== 6. the temporary keys of the main sessions: auth.dropTempAuthKeys (key_model.py)')
    sets = dict(km.SETS)
    if args.full:
        sets.update(km.FULL_SETS)
    states = 0
    for name, options in sets.items():
        model = km.KeyModel(**options)
        res = model.run()
        states += res['states']
        window = res['losses'].get('window', 0)
        print('  %-34s states %d, finals %d; %s%s' % (
            name, res['states'], res['finals'], '; '.join(sorted(res['faults'])) or 'no fault',
            '; an update lost before the first request after a renewal in %d (as in vanilla TDLib)' % window
            if window else ''))
        for fault, where in sorted(res['faults'].items()):
            fail('keys, %s: %s: %s' % (name, fault, ' > '.join(model.path(where))))
        if options.get('push') and not window:
            fail('keys, %s: the window of vanilla TDLib is not visited' % name)
    if set(KEY_MUTATIONS) != set(km.MUTATIONS):
        fail('keys: KEY_MUTATIONS does not list the mutations of key_model.py')
    for mutation in sorted(km.MUTATIONS):
        killers, faults = [], set()
        for name, options in km.SETS.items():
            model = km.KeyModel(mutations=(mutation,), **options)
            res = model.run()
            states += res['states']
            kinds = {fault.split(':')[0] for fault in res['faults']}
            if kinds:
                killers.append(name)
                faults |= kinds
            if args.examples:
                for fault, where in sorted(res['faults'].items()):
                    if fault.split(':')[0] == KEY_MUTATIONS.get(mutation):
                        print('      e.g. {%s} %s: %s' % (name, fault, ' > '.join(model.path(where))))
        print('  %-26s %-8s on %d of %d sets: %s' % (mutation, 'KILLED' if killers else 'SURVIVED', len(killers),
                                                     len(km.SETS), ', '.join(sorted(faults))))
        if KEY_MUTATIONS.get(mutation) not in faults:
            fail('keys: the mutation %s is not killed by "%s"' % (mutation, KEY_MUTATIONS.get(mutation)))
    print('  %d states' % states)


def main():
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('--full', action='store_true', help='also the large configurations (long)')
    p.add_argument('--jobs', type=int, default=min(4, os.cpu_count() or 1))
    p.add_argument('--results', help='append every finished configuration to this file and take the finished ones from it')
    p.add_argument('--json', help='write every result into this file')
    p.add_argument('--examples', action='store_true', help='print an example interleaving of each finding')
    p.add_argument('--keys', action='store_true', help='only section 6, the temporary keys')
    args = p.parse_args()
    failures = []

    def fail(message):
        failures.append(message)
        print('FAIL: ' + message)

    if args.keys:
        check_keys(args, fail)
        print('KEY MODEL CHECK %s' % ('FAILED: %d failures' % len(failures) if failures else 'PASSED'))
        return 1 if failures else 0

    sets = [(i, o) for i, o in (FULL_SETS if args.full else BOUNDED_SETS)]
    clean_sets = [(i, o) for i, o in (CLEAN_SETS_FULL if args.full else CLEAN_SETS_BOUNDED)]
    plain = [s for s in sets if not s[1].get('bfail') and not s[1].get('toolong')]
    # the old designs have no item r (results of requests are not modeled for them) and no lifetime option
    plain_old = [s for s in plain if 'r' not in [i.rstrip('0123456789') for i in s[0].split(',')]]
    mutsets = [s for s in sets if not s[1].get('toolong')]

    jobs = []
    for items, opts in sets + REPLACED_SETS + GAP_SEQ_SETS:
        for atomic in (True, False):
            jobs.append(('rc2', items, (), (), atomic, T(opts)))
    for items, opts in clean_sets:
        jobs.append(('rc2', items, (), (), False, T(opts)))
        jobs.append(('rc2', items, (), ('clean_ignores_getdifference',), False, T(opts)))
    for design in ('old', 'old_events'):
        for items, opts in plain_old:
            for atomic in (True, False):
                jobs.append((design, items, (), (), atomic, T(opts)))
    for mut in sorted(hm.MUTATIONS):
        for items, opts in with_i6_sets(mut, mutsets):
            jobs.append(('rc2', items, (mut,), (), False, T(opts)))
    for var in VARIANT_RUNS:
        for items, opts in with_i6_sets(var, mutsets):
            jobs.append(('rc2', items, (), (var,), False, T(opts)))

    started = time.time()
    results = run_jobs(jobs, args)
    by_job = {r['job']: r for r in results}

    def show(res, indent='  '):
        print('%s%-70s %s; %s' % (indent, label(res['job']), numbers(res), outcome(res)))
        if args.examples and res['example']:
            print('%s  e.g. %s' % (indent, res['example']))

    # 1. RC2
    print('=== 1. RC2 as specified (report 4, corrections 4.12)')
    cov = {}
    for items, opts in sets + REPLACED_SETS + GAP_SEQ_SETS:
        for atomic in (True, False):
            res = by_job[('rc2', items, (), (), atomic, T(opts))]
            show(res)
            for key, effects in res['cells'].items():
                cov.setdefault(tuple(key.split('|')), set()).update(effects)
            if res['dup'] or res['deadlocks'] or res['rollback_self'] or res['violations']:
                fail('RC2 %s: %s' % (label(res['job']), outcome(res)))
            # K5 is a path of the lifetime of A: only an item r, and never without the lifetime
            k5 = not opts.get('nolifetime') and all(i.rstrip('0123456789') == 'r' for key in res['lost']
                                                    for i in key.split('+'))
            if (items, opts) in GAP_SEQ_SETS:
                # only the race of vanilla TDLib: an item dropped as old after getDifference calls of TDLib's own
                if any(not i.endswith('@gap') for key in res['lost'] for i in key.split('+')):
                    fail('RC2 %s loses by RC2: %s' % (label(res['job']), outcome(res)))
                elif res['lost'] != GAP_SEQ_LOSSES[(items, atomic)]:
                    fail('RC2 %s: the race of vanilla TDLib loses in other final states than %s: %s' % (
                        label(res['job']), GAP_SEQ_LOSSES[(items, atomic)], outcome(res)))
            elif res['lost'] and not k5:
                fail('RC2 %s loses: %s' % (label(res['job']), outcome(res)))
            if res['rollback_cross'] and 'e' not in [i.rstrip('0123456789') for i in items.split(',')]:
                fail('RC2 %s: a rollback without an edit' % label(res['job']))
            for kind, limit in RESIDUE_MAX.items():
                if res['residue'].get('max ' + kind, 0) > limit:
                    fail('RC2 %s: a dual-routed %s delivered %d times' % (
                        label(res['job']), kind, res['residue']['max ' + kind]))
            for key, count in sorted(normal_b_repeats(res).items()):
                fail('RC2 %s: %s delivered %d times in the normal phase of B (P8)' % (label(res['job']), key, count))
            for key, count in sorted(switch_repeats(res).items()):
                fail('RC2 %s: %s delivered %d times in the switch (I6)' % (label(res['job']), key, count))
    print('  the losses of GAP_SEQ_SETS are the race of vanilla TDLib in normal work (README.md): an update in a '
          'container with a seq, dropped as old after a getDifference of TDLib\'s own (<item>@gap), never after one, '
          'which RC2 forced or which ended in the switch (<item>@rc2)')
    print('  known open issues of RC2, which the model shows:')
    for key, text in sorted(KNOWN.items()):
        print('    %s %s' % (key, text))

    # 2. matrix
    print('=== 2. the state x event matrix (report 6.4, refined), over the configurations of section 1')
    violations, missing = hm.check_cells(cov)
    print('  %d cells expected, %d visited, %d impossible cells or effects visited, %d required effects missing' % (
        len(hm.EXPECTED_CELLS), len(cov), len(violations), len(missing)))
    for v in violations:
        fail('matrix: ' + v)
    for m in missing:
        fail('matrix: ' + m)

    # 3. regression
    print('=== 3. v10.3.5 and v10.3.5 with ideal events instead of its timers (regression documentation)')
    for design in ('old', 'old_events'):
        lost_sets = 0
        for items, opts in plain_old:
            for atomic in (True, False):
                res = by_job[(design, items, (), (), atomic, T(opts))]
                show(res)
                lost_sets += bool(res['lost'])
        if lost_sets == 0:
            fail('%s loses nothing' % design)

    # 4. mutations
    print('=== 4. mutations of RC2 (report 6.3), non-atomic getDifference')
    base = {(items, tuple(sorted(opts.items()))): by_job[('rc2', items, (), (), False, T(opts))]
            for items, opts in mutsets + REPLACED_SETS + GAP_SEQ_SETS}
    for mut in sorted(hm.MUTATIONS):
        killers = []
        states = finals = 0
        msets = with_i6_sets(mut, mutsets)
        for items, opts in msets:
            res = by_job[('rc2', items, (mut,), (), False, T(opts))]
            states += res['states']
            finals += res['finals']
            b = base[(items, tuple(sorted(opts.items())))]
            why = []
            # only a fault, which RC2 doesn't show in the same set, kills
            lost = {k: v for k, v in res['lost'].items() if k not in b['lost']}
            dup = {k: v for k, v in res['dup'].items() if k not in b['dup']}
            if lost:
                why.append('loss ' + ','.join('%s in %d' % kv for kv in sorted(lost.items())))
            if dup:
                why.append('duplicate ' + ','.join('%s in %d' % kv for kv in sorted(dup.items())))
            if res['deadlocks']:
                why.append('%d deadlocks' % res['deadlocks'])
            if res['rollback_self']:
                why.append('rollback by one instance in %d' % res['rollback_self'])
            if res['rollback_cross'] and not b['rollback_cross']:
                why.append('rollback across instances in %d' % res['rollback_cross'])
            if res['violations']:
                why.append('matrix: ' + res['violations'][0] + (' and %d more' % (len(res['violations']) - 1)
                                                                 if len(res['violations']) > 1 else ''))
            for key, count in sorted(res['residue'].items()):
                if key.startswith('max ') and count > b['residue'].get(key, 0):
                    why.append('dual routing %s=%d (RC2 %d)' % (key[4:], count, b['residue'].get(key, 0)))
            for key, count in sorted(normal_b_repeats(res).items()):
                if count > b['residue'].get(key, 0):
                    why.append('duplicate %s delivered %d times (RC2 %d)' % (key, count, b['residue'].get(key, 0)))
            for key, count in sorted(switch_repeats(res).items()):
                why.append('duplicate %s delivered %d times (RC2 1)' % (key, count))
            if why:
                killers.append((items + ''.join(' ' + k for k, v in sorted(opts.items()) if v), why, res))
        delivery = set()
        for _, why, _ in killers:
            delivery |= {w.split(' ')[0] for w in why if w.startswith(('loss', 'duplicate'))}
        if mut in MUST_KILL_BY_DELIVERY and MUST_KILL_BY_DELIVERY[mut] not in delivery:
            fail('mutation %s is not killed by a %s' % (mut, MUST_KILL_BY_DELIVERY[mut]))
        status = 'KILLED' if killers else 'SURVIVED'
        print('  %-30s %-8s states %d, finals %d over %d sets' % (mut, status, states, finals, len(msets)))
        for name, why, res in killers:
            print('      {%s}: %s; %s' % (name, numbers(res), '; '.join(why)))
            if args.examples and res['example']:
                print('        e.g. %s' % res['example'])
        if mut in SURVIVORS:
            print('      expected to survive: ' + SURVIVORS[mut])
            if killers:
                fail('mutation %s is killed now: update SURVIVORS and the README' % mut)
        elif not killers:
            fail('mutation %s survived' % mut)

    # 5. variants
    print('=== 5. variants')
    for items, opts in clean_sets:
        strict = by_job[('rc2', items, (), (), False, T(opts))]
        relaxed = by_job[('rc2', items, (), ('clean_ignores_getdifference',), False, T(opts))]
        show(strict)
        show(relaxed)
        if relaxed['lost'] or relaxed['dup'] or relaxed['rollback_self']:
            fail('clean_ignores_getdifference %s: %s' % (items, outcome(relaxed)))
        if relaxed['states'] != strict['states']:
            print('  NOTE: the relaxed clean point reaches %d states, the strict one %d' % (
                relaxed['states'], strict['states']))
    print('    expected: ' + EXPECTED_VARIANTS['clean_ignores_getdifference'])
    for var in VARIANT_RUNS:
        rows = [by_job[('rc2', items, (), (var,), False, T(opts))] for items, opts in with_i6_sets(var, mutsets)]
        for res in rows:
            if res['lost'] or res['dup'] or res['rollback_cross'] or any(k.startswith('max ') for k in res['residue']):
                show(res)
        print('    expected: ' + EXPECTED_VARIANTS[var])
        if var == 'i6_vanilla_in_normal' and not any(r['lost'] for r in rows):
            fail('i6_vanilla_in_normal loses nothing')
        if var == 'content_keys_kept' and not any(r['residue'].get('max u', 0) > 1 for r in rows):
            fail('content_keys_kept removes the dual-routing residue: update KNOWN K3 and 5.3')
        if var == 'newest_version_guard' and (any(r['rollback_cross'] for r in rows) or
                                              not any(r['lost'] for r in rows)):
            fail('newest_version_guard: rollbacks remain or nothing is lost')
        if var == 'clean_ignores_getdifference':
            # the rule of the code: like RC2, no loss except K5 in the lifetime path, no duplicate, no deadlock
            for r in rows:
                opts = dict(r['job'][5])
                k5 = not opts.get('nolifetime') and all(i.rstrip('0123456789') == 'r' for key in r['lost']
                                                        for i in key.split('+'))
                if (r['lost'] and not k5) or r['dup'] or r['deadlocks'] or r['rollback_self']:
                    fail('clean_ignores_getdifference %s: %s' % (label(r['job']), outcome(r)))
        if var == 'bfail_unseeded' and not any(r['lost'] for r in rows if dict(r['job'][5]).get('bfail')):
            fail('bfail_unseeded loses nothing: K2 could be fixed by unseeded records alone')
        if var in I6_VARIANTS:
            for r in rows:
                items, opts = r['job'][1], dict(r['job'][5])
                b = base[(items, T(opts))]
                k5 = not opts.get('nolifetime') and all(i.rstrip('0123456789') == 'r' for key in r['lost']
                                                        for i in key.split('+'))
                expected_lost = set() if var == 'i6_always' else set(b['lost'])
                if (set(r['lost']) - expected_lost and not k5) or r['dup'] or r['deadlocks'] or r['rollback_self']:
                    fail('%s %s: %s' % (var, label(r['job']), outcome(r)))
                if any(count > b['residue'].get(key, 0) for key, count in r['residue'].items()):
                    fail('%s %s: more deliveries of a dual-routed update: %s' % (var, label(r['job']), outcome(r)))
        if var == 'a_relay_only':
            if not any(r['rollback_cross'] for r in rows):
                fail('a_relay_only removes K1: reconsider P18')
            if not any(k.startswith('r') for r in rows for k in r['lost']):
                fail('a_relay_only loses no update from a result of a request')

    check_keys(args, fail)

    total_states = sum(r['states'] for r in results)
    print('=== %d configurations, %d states, %.0f seconds with %d jobs' % (
        len(results), total_states, time.time() - started, args.jobs))
    if args.json:
        with open(args.json, 'w') as f:
            json.dump([dict(r, job=label(r['job'])) for r in results], f, indent=1, sort_keys=True)
    if failures:
        print('MODEL CHECK FAILED: %d failures' % len(failures))
        return 1
    print('MODEL CHECK PASSED')
    return 0


if __name__ == '__main__':
    sys.exit(main())

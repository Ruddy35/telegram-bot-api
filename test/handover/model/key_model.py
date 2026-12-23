#!/usr/bin/env python3
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""Exhaustive interleaving model of the temporary keys of the main sessions: which keys auth.dropTempAuthKeys keeps.

handover_model.py explores the updates of one switch and takes the keys as given. This model explores the keys: their
renewals (every session renews its key once in 23-24 hours), the hand over and the continuation of the sessions, the
records of sessions, which nothing continues, and the requests of TempAuthKeyWatchdog, in every order of the events and
without any time. The two models are separate, because the updates and the keys meet in one fact only, which this model
has too: an update, which the server assigns to a session, that nobody reads, is lost.

The server (VERIFICATION.md, "The renewal of the temporary keys"):
  * it keeps a key and its session, until an auth.dropTempAuthKeys without the key arrives (the expiration of a renewed
    key 120 seconds later is time and isn't modeled: a key, which only expires, is a failure);
  * it assigns an update to the session of any key, which it keeps, also of one, which nobody uses anymore;
  * getDifference passes an update assigned to a session of a key, which it keeps, without returning it, and returns it
    after the key was dropped, if no getDifference passed it before.

TDLib (td-patches 0003, 0004 and 0008; Session.cpp, TempAuthKeyWatchdog.h), per instance: the main Sessions with their
keys, the options xkeep_temp_auth_keys, xsingle_main_session and xprepare_successor_key, the watchdog with the queue of
its messages, the registered and the unregistered keys, the need of a request and the request in flight; in the process:
the records of the handed over sessions and the keys of the live Sessions. The repeated requests of vanilla TDLib (every
5 seconds, 6 times) are a safety net by time and aren't modeled.

The faults:
  * "dropped": a key, which a running Session uses, is dropped, or a Session continues a record, whose key was dropped;
  * "forgotten": a request drops a record, which a Session was still going to continue, with what the server keeps in it;
  * "kept": a request keeps a key, which went out of use before the request was made, though the watchdog knew it;
  * "idle": no watchdog has anything to do, and a key, which a Session of a running instance replaced, isn't dropped;
  * "final": without a next step the server keeps a key, which no running Session uses, or a Session uses a dropped one;
  * "lost": an update is lost in a key, which a request should have dropped before, as in v10.3.6.
An update, which is assigned to the replaced key, before the server handled the first request after the renewal, and
which a getDifference passed meanwhile, is lost in every TDLib: it is counted ("window"), not judged.
"""
import sys

MUTATIONS = {
    'v10_3_6': 'the code of v10.3.6: a record is kept with its key, until the Session, which continued it, is closed, or, '
               'if nobody continues it, until the key expires; no request is made while two instances run',
    'claimed_key_unprotected': 'the key of a continued session is in no table, until the watchdog registers it (TM18)',
    'renewal_not_noticed': 'the renewal of a key does not change the key of the live Session',
    'unneeded_records_kept': 'a record, which no main session of the instance is going to continue, is kept',
    'successor_record_kept': 'the record of the session of td-patch 0004 is kept, when no next instance needs it',
    'records_not_awaited': 'the records are judged by the number of the main sessions also while two instances run',
    'waiting_records_dropped': 'a growing instance drops every record, which it did not continue yet',
    'no_request_in_handover': 'a key replaced while two instances run waits for the end of the handover',
    'other_instance_ignored': 'a request made while two instances run keeps only what the watchdog itself registered',
    'request_not_postponed': 'a request made for a replaced key, while two instances run, replaces the postponed one',
    'unregistered_forgotten': 'a request, which failed, forgets the unregistered keys',
}

NONE, RUN, CLOSING, CLOSED = range(4)
SUCC = 9  # the slot of the session of td-patch 0004
# the fields of an instance; a main Session is (slot, its key or None, the key in the table of live Sessions, the key
# registered with the watchdog); a request in flight is (kept keys, the keys of the server at the request, the keys out
# of use at the request, whether the server handled it, the unregistered keys of the request)
(PHASE, KEEP, SINGLE, PREP, SESS, QUEUE, IDS, UNREG, NEED, FLIGHT) = range(10)
# the fields of a state: the instances A (old), B (next) and C (the second attempt of B, or
# the normal instance after both attempts failed and A was closed); the records (slot, key, the
# owner or None); the keys of the server; the keys, which a request kept wrongly; the last key of every slot; the keys in
# the database of the next instance; the renewals, forgotten keys and failed requests left; the update; the stage of the server; the replaced
# keys (the instance, the key); the slots of the records, which a request dropped
(F_A, F_B, F_C, F_RECS, F_SRV, F_KEPT, F_GENS, F_DB, F_LEFT, F_PUSH, F_FLAGS, F_GONE, F_ERASED) = range(13)
INSTANCES = ((F_A, 'A'), (F_B, 'B'), (F_C, 'C'))
NO_INSTANCE = (NONE, False, False, False, (), (), frozenset(), frozenset(), False, None)


def put(fields, changes):
    result = list(fields)
    for field, value in changes.items():
        result[field] = value
    return tuple(result)


class KeyModel:
    def __init__(self, na=2, nb=None, renewals=1, push=False, cancel=False, fail=False, successor=False, forget=False,
                 error=False, mutations=()):
        for m in mutations:
            assert m in MUTATIONS, m
        self.na = na  # the main sessions of A
        self.nb = na if nb is None else nb  # the main sessions of the next instance after its growth
        self.renewals = renewals
        self.push = push
        self.cancel = cancel
        self.fail = fail  # failures of the next instance before its growth
        self.successor = successor  # A prepares a key for the next instance (td-patch 0004)
        self.forget = 1 if forget else 0  # the server forgets a key in use
        self.error = 1 if error else 0  # a request fails
        self.mut = frozenset(mutations)
        self.old = 'v10_3_6' in self.mut

    # ------------------------------------------------------------------ facts
    @staticmethod
    def sessions(st):
        return [s for f, _ in INSTANCES for s in st[f][SESS]]

    def used(self, st):
        """The keys, which the running Sessions use, as the oracle knows it."""
        return {s[1] for s in self.sessions(st) if s[1] is not None}

    @staticmethod
    def waiting(st):
        """The keys of the records, which aren't continued yet."""
        return {r[1] for r in st[F_RECS] if r[2] is None}

    def out_of_use(self, st):
        return st[F_SRV] - self.used(st) - self.waiting(st)

    @staticmethod
    def has(inst, slot):
        return any(s[0] == slot for s in inst[SESS])

    def is_needed(self, st, f, slot):
        """is_handed_over_session_needed (Session.cpp)."""
        inst = st[f]
        if (inst[KEEP] or inst[SINGLE]) and 'records_not_awaited' not in self.mut:
            return True
        if slot == SUCC:
            return inst[PREP] or 'successor_record_kept' in self.mut
        if 'waiting_records_dropped' in self.mut:
            return False
        count = 1 if inst[SINGLE] else self.na if f == F_A else self.nb
        return slot < count or 'unneeded_records_kept' in self.mut

    # ------------------------------------------------------------------ the Sessions
    @staticmethod
    def new_key(st, slot):
        gens = dict(st[F_GENS])
        gens[slot] = gens.get(slot, -1) + 1
        return (slot, gens[slot]), tuple(sorted(gens.items()))

    def open_session(self, st, f, slot, name, flags=()):
        """A main Session is created: it continues the record with its name, #0 of a next instance also that of 0004."""
        inst = st[f]
        records = [r for r in st[F_RECS] if r[0] == slot and r[2] is None]
        if not records and not any(r[0] == slot for r in st[F_RECS]) and inst[SINGLE] and slot == 0:
            records = [r for r in st[F_RECS] if r[0] == SUCC and r[2] is None]
        # the key saved under the name of the session: of the copy of the database, but not for #0 of a next instance
        loaded = dict(st[F_DB]).get(slot) if f != F_A and not inst[SINGLE] else None
        recs, srv, gens, faults, push = st[F_RECS], st[F_SRV], st[F_GENS], [], st[F_PUSH]
        queue = inst[QUEUE]
        if records:
            key = records[0][1]
            recs = recs - {records[0]}
            if self.old:
                recs = recs | {(records[0][0], key, (f, slot))}
            if key not in srv:
                faults.append('dropped: a Session continues a record, whose key was dropped')
            if loaded is not None and loaded != key:
                queue += (('reg', loaded), ('reg', key), ('unreg', loaded))
            else:
                queue += (('reg', key),)
            if push is not None and push[0] == 'assigned' and push[1] == key:
                push = ('delivered',)  # parked for the continued session
        else:
            if slot in st[F_ERASED]:
                faults.append('forgotten: a Session is created after a request dropped the record, which it continues')
            key, gens = self.new_key(st, slot)
            srv = srv | {key}
            queue += (('reg', key),)
        table = None if 'claimed_key_unprotected' in self.mut else key
        inst = put(inst, {SESS: tuple(sorted(inst[SESS] + ((slot, key, table, key),))), QUEUE: queue})
        return name, put(st, {f: inst, F_RECS: recs, F_SRV: srv, F_GENS: gens, F_PUSH: push,
                              F_FLAGS: st[F_FLAGS] | frozenset(flags)}), faults

    def close_session(self, st, f, slot):
        """Session::close: the live Session becomes a record in one step, unless another one with its name runs."""
        inst = st[f]
        session = [s for s in inst[SESS] if s[0] == slot][0]
        inst = put(inst, {SESS: tuple(s for s in inst[SESS] if s[0] != slot),
                          QUEUE: inst[QUEUE] + (('unreg', session[3]),)})
        recs = st[F_RECS]
        if self.old:
            recs = frozenset(r for r in recs if r[2] != (f, slot))
        following = put(st, {f: inst})
        if session[1] is not None and not any(s[0] == slot for s in self.sessions(following)):
            recs = frozenset(r for r in recs if r[0] != slot) | {(slot, session[1], None)}
        return put(following, {F_RECS: recs})

    def session_steps(self, st):
        renewals, forgets, errors = st[F_LEFT]
        for f, name in INSTANCES:
            inst = st[f]
            if inst[PHASE] not in (RUN, CLOSING):
                continue
            for slot, key, table, registered in inst[SESS]:
                others = tuple(s for s in inst[SESS] if s[0] != slot)
                if key is None or renewals > 0:
                    new, gens = self.new_key(st, slot)
                    entry = (slot, new, table if 'renewal_not_noticed' in self.mut else new, new)
                    changed = put(inst, {SESS: tuple(sorted(others + (entry,), key=lambda s: s[0])),
                                         QUEUE: inst[QUEUE] + (('reg', new), ('unreg', registered))})
                    yield 'renew %s#%d' % (name, slot), put(st, {
                        f: changed, F_SRV: st[F_SRV] | {new}, F_GENS: gens,
                        F_GONE: st[F_GONE] if key is None else st[F_GONE] | {(f, key)},
                        F_LEFT: (renewals - (key is not None), forgets, errors)}), []
                if key is not None and forgets > 0:
                    # the transport error 404 or AUTH_KEY_PERM_EMPTY: the Session drops the key and creates another one
                    entry = (slot, None, None, registered)
                    changed = put(inst, {SESS: tuple(sorted(others + (entry,), key=lambda s: s[0]))})
                    yield 'forget %s#%d' % (name, slot), put(st, {
                        f: changed, F_SRV: st[F_SRV] - {key}, F_LEFT: (renewals, forgets - 1, errors)}), []

    # ------------------------------------------------------------------ TempAuthKeyWatchdog
    def make_request(self, st, f):
        """The request of the watchdog, if it needs one and the options let it: (kept keys, records) or None."""
        inst = st[f]
        if not inst[NEED] or inst[FLIGHT] is not None or inst[PHASE] != RUN:
            return None
        keep = set(inst[IDS])
        recs = st[F_RECS]
        if self.old:
            return None if inst[KEEP] else (frozenset(keep | {r[1] for r in recs}), recs)
        if not (inst[KEEP] and 'other_instance_ignored' in self.mut):
            keep |= {s[2] for s in self.sessions(st) if s[2] is not None}
            for r in st[F_RECS]:
                if self.is_needed(st, f, r[0]):
                    keep.add(r[1])
                else:
                    recs = recs - {r}
        if inst[KEEP] and ('no_request_in_handover' in self.mut or inst[UNREG] <= keep):
            return None  # postponed (xkeep_temp_auth_keys), because no key was replaced
        return frozenset(keep), recs

    def watchdog_steps(self, st):
        for f, name in INSTANCES:
            inst = st[f]
            if inst[PHASE] != RUN:
                continue
            if inst[QUEUE]:
                kind, key = inst[QUEUE][0]
                changes = {QUEUE: inst[QUEUE][1:], NEED: True}
                if kind == 'reg':
                    changes[IDS] = inst[IDS] | {key}
                else:
                    changes[IDS] = inst[IDS] - {key}
                    changes[UNREG] = inst[UNREG] | {key}
                yield '%s watchdog gets %s %s' % (name, kind, key), put(st, {f: put(inst, changes)}), []
            request = self.make_request(st, f)
            if request is not None:
                keep, recs = request
                following = put(st, {F_RECS: recs,
                                     F_ERASED: st[F_ERASED] | {rec[0] for rec in st[F_RECS] - recs}})
                # what the watchdog still has registered, because the message is on its way, its next request drops
                flight = (keep, st[F_SRV], frozenset(self.out_of_use(following) - inst[IDS]), False, inst[UNREG])
                # while two instances run, the postponed request is still needed after a request for a replaced key
                need = inst[KEEP] and 'request_not_postponed' not in self.mut
                yield '%s requests auth.dropTempAuthKeys' % name, put(
                    following, {f: put(inst, {NEED: need, FLIGHT: flight, UNREG: frozenset()})}), []
            if inst[FLIGHT] is not None and not inst[FLIGHT][3]:
                keep, known, unused, _, unregistered = inst[FLIGHT]
                # a key created since the request is a race of every TDLib, whose Session creates another key
                dropped = (st[F_SRV] & known) - keep
                srv = st[F_SRV] - dropped
                faults = []
                if dropped & self.used(st):
                    faults.append('dropped: a request drops the key of a running Session')
                if unused & srv:
                    faults.append('kept: a request keeps a key, which nobody uses')
                push = st[F_PUSH]
                if push is not None and push[0] == 'assigned' and push[1] in dropped:
                    push = ('lost', push[2]) if push[2] else ('delivered',)
                yield 'the server handles the request of %s' % name, put(st, {
                    f: put(inst, {FLIGHT: (keep, known, unused, True, unregistered)}), F_SRV: srv,
                    F_KEPT: st[F_KEPT] | (unused & srv), F_PUSH: push}), faults
                renewals, forgets, errors = st[F_LEFT]
                if errors > 0:
                    back = frozenset() if 'unregistered_forgotten' in self.mut else unregistered
                    yield 'the request of %s fails' % name, put(st, {
                        f: put(inst, {FLIGHT: None, NEED: True, UNREG: inst[UNREG] | back}),
                        F_LEFT: (renewals, forgets, errors - 1)}), []
            elif inst[FLIGHT] is not None:
                yield '%s gets the answer' % name, put(st, {f: put(inst, {FLIGHT: None})}), []

    # ------------------------------------------------------------------ an update and getDifference
    def push_steps(self, st):
        push = st[F_PUSH]
        if push is None:
            for key in sorted(st[F_SRV] - self.used(st)):  # the session of a key in use is read
                yield 'an update is assigned to the session of %s' % (key,), put(
                    st, {F_PUSH: ('assigned', key, '')}), []
        elif push[0] == 'assigned' and not push[2] and any(st[f][PHASE] == RUN for f, _ in INSTANCES):
            cause = 'kept' if push[1] in st[F_KEPT] else 'window'
            yield 'getDifference passes the update', put(st, {F_PUSH: ('assigned', push[1], cause)}), []

    # ------------------------------------------------------------------ the Bot API server: the handover
    def server_steps(self, st):
        a, b, c = st[F_A], st[F_B], st[F_C]
        flags = st[F_FLAGS]
        if a[PHASE] == RUN and b[PHASE] == NONE and 'cancelled' not in flags:
            if self.successor and 'prepared' not in flags and 'cut' not in flags:
                key, gens = self.new_key(st, SUCC)
                yield 'A prepares a key (0004)', put(st, {
                    F_A: put(a, {PREP: True, QUEUE: a[QUEUE] + (('reg', key),)}), F_SRV: st[F_SRV] | {key},
                    F_GENS: gens, F_RECS: st[F_RECS] | {(SUCC, key, None)}, F_FLAGS: flags | {'prepared'}}), []
            if 'cut' not in flags:
                yield 'the cut: A keeps the keys', put(st, {
                    F_A: put(a, {KEEP: True}), F_FLAGS: flags | {'cut'}}), []
            elif 'released' not in flags:
                yield 'A releases #0', put(self.close_session(st, F_A, 0), {F_FLAGS: flags | {'released'}}), []
            if 'released' in flags or ('cut' in flags and 'prepared' in flags):
                yield 'B starts', put(st, {
                    F_B: put(b, {PHASE: RUN, KEEP: True, SINGLE: True}),
                    F_DB: tuple(sorted((s[0], s[1]) for s in a[SESS] if s[1] is not None))}), []
            if self.cancel and ('cut' in flags or 'prepared' in flags):
                yield 'cancel', put(st, {F_A: put(a, {KEEP: False}), F_FLAGS: flags | {'cancelled'}}), []
        if a[PHASE] == RUN and 'cancelled' in flags and a[PREP]:
            yield 'A cancels its preparation', put(st, {
                F_A: put(a, {PREP: False, QUEUE: a[QUEUE] + (('unreg', (SUCC, 0)),)})}), []
        if a[PHASE] == RUN and not self.has(a, 0) and ('cancelled' in flags or 'taken over' in flags):
            yield self.open_session(st, F_A, 0, 'A opens #0 again')
        if b[PHASE] == CLOSED and c[PHASE] == NONE:
            yield 'C starts, the second attempt', put(st, {F_C: put(c, {PHASE: RUN, KEEP: True, SINGLE: True})}), []
        if c[PHASE] == CLOSED and a[PHASE] == RUN and 'taken over' not in flags:
            yield 'A takes over', put(st, {F_FLAGS: flags | {'taken over'}}), []
        if a[PHASE] == RUN and 'taken over' in flags and self.has(a, 0):
            yield 'A closes at a clean point', put(st, {
                F_A: put(a, {PHASE: CLOSING}),
                F_DB: tuple(sorted((s[0], s[1]) for s in a[SESS] if s[1] is not None))}), []
        if a[PHASE] == CLOSED and c[PHASE] == CLOSED and 'taken over' in flags and 'started anew' not in flags:
            yield 'a normal instance starts', put(st, {
                F_C: put(NO_INSTANCE, {PHASE: RUN}), F_FLAGS: flags | {'started anew'},
                F_GONE: frozenset(x for x in st[F_GONE] if x[0] != F_C)}), []
        for f, name in INSTANCES[1:]:
            inst = st[f]
            if inst[PHASE] != RUN:
                continue
            if inst[SINGLE] and not self.has(inst, 0):
                yield self.open_session(st, f, 0, name + ' opens #0')
            if inst[SINGLE] and self.has(inst, 0):
                if self.fail:
                    yield name + ' fails', put(st, {f: put(inst, {PHASE: CLOSING})}), []
                if a[PHASE] == RUN:
                    yield 'A closes', put(st, {F_A: put(a, {PHASE: CLOSING})}), []
                if a[PHASE] == CLOSED:
                    yield name + ' grows', put(st, {f: put(inst, {SINGLE: False})}), []
            if not inst[SINGLE]:
                if inst[KEEP]:
                    yield name + ' drops the unused keys again', put(st, {f: put(inst, {KEEP: False})}), []
                for slot in range(self.nb):
                    if not self.has(inst, slot):
                        yield self.open_session(st, f, slot, '%s opens #%d' % (name, slot))
                        break
        for f, name in INSTANCES:
            inst = st[f]
            if inst[PHASE] == CLOSING:
                # the Sessions close one by one in any order; the watchdog of a closing instance makes no request
                for session in inst[SESS]:
                    yield 'close %s#%d' % (name, session[0]), self.close_session(st, f, session[0]), []
                if not inst[SESS]:
                    yield name + ' is closed', put(st, {f: put(NO_INSTANCE, {PHASE: CLOSED})}), []

    def steps(self, st):
        for step in self.watchdog_steps(st):
            yield step
        for step in self.session_steps(st):
            yield step
        for step in self.server_steps(st):
            yield step
        if self.push:
            for step in self.push_steps(st):
                yield step

    # ------------------------------------------------------------------ the exploration
    def initial(self):
        keys = [(slot, 0) for slot in range(self.na)]
        a = put(NO_INSTANCE, {PHASE: RUN, SESS: tuple((key[0], key, key, key) for key in keys), IDS: frozenset(keys)})
        return (a, NO_INSTANCE, NO_INSTANCE, frozenset(), frozenset(keys), frozenset(), tuple(keys), (),
                (self.renewals, self.forget, self.error), None, frozenset(), frozenset(), frozenset())

    def idle_fault(self, st):
        """No watchdog has anything to do, and a key replaced by a Session of a running instance isn't dropped. A key
        replaced by a closed instance, whose watchdog had no time to drop it, waits for the request after the growth."""
        running = [st[f] for f, _ in INSTANCES if st[f][PHASE] == RUN]
        if any(inst[QUEUE] or inst[FLIGHT] is not None for inst in running) or \
                any(self.make_request(st, f) is not None for f, _ in INSTANCES):
            return False
        return any(st[f][PHASE] == RUN and key in st[F_SRV] for f, key in st[F_GONE])

    def run(self, limit=None):
        """Explores every state: the numbers of the states and the final states, the faults, the losses."""
        start = self.initial()
        self.seen = {start: None}
        todo = [start]
        faults, losses, finals = {}, {}, 0
        while todo:
            st = todo.pop()
            is_final = True
            for name, following, step_faults in self.steps(st):
                is_final = False
                for fault in step_faults:
                    faults.setdefault(fault, (st, name))
                if following not in self.seen:
                    self.seen[following] = (st, name)
                    todo.append(following)
            if self.idle_fault(st):
                faults.setdefault('idle: a replaced key is kept, and no request is going to drop it', (st, None))
            if is_final:
                finals += 1
                if any(st[f][PHASE] == RUN for f, _ in INSTANCES):
                    if st[F_SRV] - self.used(st):
                        faults.setdefault('final: the server keeps a key, which nobody uses', (st, None))
                    if self.used(st) - st[F_SRV]:
                        faults.setdefault('final: a running Session uses a dropped key', (st, None))
                    push = st[F_PUSH]
                    if push is not None and push[0] != 'delivered':
                        cause = push[1] if push[0] == 'lost' else 'kept'
                        losses[cause] = losses.get(cause, 0) + 1
                        if cause == 'kept':
                            faults.setdefault('lost: an update is lost in a key, which should have been dropped before',
                                              (st, None))
            if limit is not None and len(self.seen) > limit:
                raise RuntimeError('more than %d states' % limit)
        return {'states': len(self.seen), 'finals': finals, 'faults': faults, 'losses': losses}

    def path(self, fault):
        """The steps, which lead to the fault."""
        state, last = fault
        names = [] if last is None else [last]
        while self.seen[state] is not None:
            state, name = self.seen[state]
            names.append(name)
        return names[::-1]


# name -> the arguments of KeyModel
SETS = {
    'handover': dict(na=2, renewals=1),
    'handover, an update': dict(na=2, renewals=1, push=True),
    'two renewals': dict(na=2, renewals=2),
    'three sessions': dict(na=3, renewals=1),
    'fewer sessions in B': dict(na=3, nb=2, renewals=1),
    'fewer sessions in B, an update': dict(na=2, nb=1, renewals=1, push=True),
    'more sessions in B': dict(na=2, nb=3, renewals=1),
    'a cancel': dict(na=2, renewals=1, cancel=True, push=True),
    'failures of B': dict(na=2, renewals=1, fail=True),
    'a prepared key (0004)': dict(na=2, renewals=1, successor=True, cancel=True),
    'a forgotten key': dict(na=2, renewals=1, forget=True),
    'a failed request': dict(na=2, renewals=1, error=True),
}
# the sets of --full
FULL_SETS = {
    'two renewals, an update': dict(na=2, renewals=2, push=True),
    'three sessions, two renewals': dict(na=3, renewals=2),
    'failures of B, an update': dict(na=2, renewals=1, fail=True, push=True, cancel=True),
    'failures of B, two renewals': dict(na=2, renewals=2, fail=True),
    'a prepared key (0004), an update': dict(na=2, renewals=1, successor=True, cancel=True, push=True, fail=True),
}


def main():
    args = sys.argv[1:]
    names = [name for name in list(SETS) + list(FULL_SETS) if not args or args[0] == name]
    mutations = [m for m in args[1:] if m != '--examples']
    for name in names:
        model = KeyModel(mutations=mutations, **(SETS.get(name) or FULL_SETS[name]))
        result = model.run()
        print('%s: %d states, %d final, losses %s' % (name, result['states'], result['finals'], result['losses']))
        for fault, where in sorted(result['faults'].items()):
            print('  FAULT', fault)
            if '--examples' in args:
                for step in model.path(where):
                    print('      ', step)


if __name__ == '__main__':
    main()

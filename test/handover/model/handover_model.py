#!/usr/bin/env python3
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""Exhaustive interleaving model of the switch of a hot handover: no time at all, only the order of events.

A model state holds the server sessions of the bot, the TDLib instances A (old) and B (new), the in-process relay of
pushes, the server guard of duplicates and the getUpdates queue of the bot. Every step is one event; the explorer
visits every reachable state, and the oracle checks every final state: each created update reaches getUpdates exactly
once. The designs:

  old         v10.3.5: the cut after a time-based quiet wait, B with a new #0 of its own, A closed offline after a
              time-based quiet wait with #0 orphaned and #1.. continued without seeded duplicate checkers, the 0005 rules
              "before the first getDifference" and "PTS up to the start of getDifference", HandoverDedup from the commit
  old_events  v10.3.5 with each timer replaced by its ideal fact: the cut and the close wait for an empty mailbox of A
  rc2         "relay and continue" of the report (section 4) with the corrections of 4.12 and the decisions of step 3:
              the guard from Preparing, the relay from Pausing, the clean point (markers through the same path as
              pushes, nothing held, no running getDifference), #0 released at the cut by the fact of its published
              record, A closed with the network on, when it holds nothing (K5), every session continued exactly once
              with seeded duplicate checkers, B copying its own pushes until it is normal (K2), the always-on queued
              bit for messages of channels and versions of edits (K4), the identity rule I5 (the S rule only for a
              cold start, never for the successor), I6 by the identity of a container, its seq, in the switch

The abstract server (doc api/datacenter, mtproto/description; the report, 4.4 R1-R4):
  * every update is routed at its creation to one session of the bot (with --duprouting an update without an
    identifier also to two sessions, R4); a session without a connection parks it (T1);
  * a session re-sends the messages, which the client didn't acknowledge, on its next connection with the same msg_id
    (R1); a Session object drops a msg_id it received (its duplicate checker, which a seeded continuation keeps);
  * getDifference returns the PTS updates after the PTS of the caller, but may omit any of them (T2: every subset is
    explored); QTS updates are never omitted (R2); the seq of the answer is the current seq of the server.

Update kinds and their identity: m<k> a new message of a private chat (PTS; queued bit of the common box), e<k> an edit
of the first message (PTS; the key with the edit date), c<k> a callback query (a pack with seq 0; the query ring),
u<k> an update without an identifier (a pack with seq 0; the content keys of HandoverDedup), cs<k> and us<k> the same in
a container with a seq (the seq rules of UpdatesManager::on_pending_updates and I6: a getDifference returns the seq, but
not such updates, so it passes a container, which is on its way), q<k> a QTS update (no guard; A
drops it after the retirement), ch<k> a message of a channel (channel PTS; HandoverDedup and the queued bit), r<k> an
update in the result of a request of the instance, which serves requests (PTS; no push carries it, so it is never
copied). The second message replies
to the first one and a callback query targets the first message: handling them loads that message (known is not
delivered, P7).

The model checks the logic of the schemes, not their implementation (report, 4.4 and 7.1 p. 8).
"""
import sys
from itertools import combinations, product

DESIGNS = ('old', 'old_events', 'rc2')
# the phases of A in the order, in which it passes them; C (cancelled) can follow A1, A2 and A3
PHASES_A = ('A0', 'A1', 'A2', 'A3', 'C', 'A4', 'A5', 'A5off', 'A6', 'A7')

MUTATIONS = {
    # mutation: what it breaks (report 6.3)
    'no_relay': 'A never copies pushes to B',
    'no_clean': 'the cut does not wait for the clean point',
    'old_rule': 'the 0005 rules "before the first getDifference" and "PTS up to the start" and known = loaded',
    'orphan0': '#0 of A is not released at the cut and is orphaned at the close; B creates a new #0',
    'no_seed': 'continued sessions get new duplicate checkers (P1)',
    'relay_after_enqueue': 'the copy is made when Td dequeues the push, not when the Session parses it',
    'relay_not_fifo': 'B handles relay copies in any order',
    'successor_drops_postponed': 'the successor drops updates received during its first getDifference',
    'oldseq_dropped': 'unsequenced updates of a container with an old seq are dropped for every source',
    'oldseq_unrestricted': 'unsequenced updates of a container with an old seq are handled for every source (P8)',
    'cancel_without_reset': 'a cancel does not reset xfirst_main_session: A never takes back its released #0',
    'identity_ignores_edit_date': 'a skipped edit is dropped when the message is known, whatever its edit date',
    'identity_uses_have_message': 'I5 treats a loaded message as delivered (have_message_force, P7)',
    's_rule_successor': 'the successor drops a skipped message with PTS up to its start state S (4.12 p. 1)',
    'release_not_awaited': 'the commit does not wait for the published record of #0 (P5)',
    'record_ttl_expires': 'a record of a handed over session expires before its continuation (P6, 4.12 p. 3)',
    'guard_forgets_other_instance': 'HandoverDedup does not skip a copy remembered by the other instance',
    'guard_from_commit': 'HandoverDedup starts at the commit instead of Preparing (dedup_late of stage22)',
    'subscribe_not_atomic': 'B takes the journal and becomes the consumer in two steps: a copy published between is lost',
    'queued_bit_common_only': 'the queued bit covers only new messages of the common box, not messages of channels and '
                              'edits (v10.3.5 and steps 1-2; K4)',
    'gate_ignores_held': 'the gate of A closes A while it holds updates or runs getDifference: an update from the result '
                         'of a request of A, which A holds in a gap, is lost (K5)',
    'bfail_seeded_no_relay': 'B does not copy its own pushes to the relay: a failed B returns seeded records, and what it '
                             'received and did not handle is lost for its second attempt (steps 1-2; K2)',
    'markers_ignored': 'the clean point does not wait for the relay markers: a push parsed before the relay, which is '
                       'still on its way to UpdatesManager, is neither handled before the cut nor copied (TM22)',
    'successor_saves_state': 'B saves and confirms its update state before it is authorized, so that its second '
                             'attempt starts from the state of the failed B, not from the cut state S (stage 4)',
    'journal_erased_at_close': 'the journal is erased, when A is closed and no consumer is subscribed, also while the '
                               'second attempt of a failed B is coming (stage 4)',
    'i6_limit_at_continuation': 'the limit of I6 is the seq of the instance at the continuation, not the seq of a '
                                'getDifference after it',
    'i6_received_again': 'I6 processes every container with an old seq, also a received one: the copy of an update, '
                         'which the server routed to two sessions, is delivered again (the defect B1 of the final '
                         'verification, when the limit is unknown)',
    'i6_only_continued_sessions': 'I6 only for relay copies and sessions, which continue one of A: a container on a '
                                  'session of B, which continues nothing, or on a session of A is dropped, when a '
                                  'getDifference passed it (F4 of the review of round 3)',
    'i6_new_session_ignored': 'a new session of B in place of one, which it does not continue, does not open the scope '
                              'of I6 again: the getDifference, which it forces, makes its containers old',
    'i6_ends_during_relay': 'the scope of I6 ends with the first getDifference after a continuation, although the relay '
                            'is on (the limit before the fix of F4)',
    'i6_passed_in_scope_only': 'the containers, which a getDifference passed, are remembered only in the scope of I6: '
                               'one, which was on its way at the start of the relay, is dropped',
}

VARIANTS = {
    'clean_ignores_getdifference': 'the clean point and the gate of A do not wait for the end of a running '
                                   'getDifference (the relaxation of 4.12 p. 2, the rule of the code before stage 5)',
    'i6_vanilla_in_normal': 'B drops unsequenced updates of an old container in B5 as vanilla TDLib (the cell of 6.4)',
    'content_keys_kept': 'HandoverDedup keeps a content key after its first skip until the overlap ends (5.3)',
    'newest_version_guard': 'the server skips a message or an edit older than the newest version queued (a candidate)',
    'queued_bit_all': 'the always-on queued bit covers messages of channels and every version of an edit (the K4 '
                      'decision; always on in rc2 unless the mutation queued_bit_common_only)',
    'bfail_unseeded': 'B does not copy its own pushes; a failed B returns its records unseeded, so that its second '
                      'attempt handles the repeats of the server (the first K2 candidate)',
    'a_relay_only': 'A delivers nothing to the bot after the commit and only copies its pushes to B (P18, the K1 '
                    'candidate)',
    'i6_always': 'I6 in every instance at any time, also in normal work: a container, which a getDifference passed, is '
                 'never dropped (a change of vanilla TDLib in normal work, a deferred option)',
    'getdifference_repeated': 'a getDifference, during which an instance continued a session, is followed by one more '
                              '(the fix of B1, which the identity of a container replaced)',
}

# fields of a state tuple; F_KEY: the packed state, from which unpack() made the tuple (None in the initial state)
(F_PA, F_PB, F_CREATED, F_SESS, F_A, F_B, F_RELAY, F_GUARD, F_BOT, F_FL, F_DUAL, F_S, F_KEY) = range(13)
# fields of an instance tuple
(I_ALIVE, I_ONLINE, I_CLOSED, I_PTS, I_HELD, I_QTS, I_QHELD, I_SEQ, I_SHELD, I_CHPTS, I_CHHELD, I_GD, I_GDDONE,
 I_GDSTART, I_GDFIRST, I_FORCED, I_POST, I_SENT, I_LOADED, I_VER, I_MBOX, I_RETIRED, I_QBUF, I_ID, I_SUCC,
 I_S, I_AUTH, I_CBUF, I_OSL, I_OSLNEED, I_OSLARM, I_PASS) = range(32)
# I_AUTH: the Client of the instance is authorized; before that it keeps every update of TDLib (I_CBUF: the deliveries
# in their order, ('m'|'e'|'u'|'q', item, version)), which a failure of the instance loses; I_PASS: the containers with a
# seq, which a getDifference passed and the instance never received; I_OSLNEED: the scope of I6 is open; I_OSL: its limit
# after its end, the seq of the getDifference, which ended it (0 before); I_OSLARM: the running getDifference was
# requested after the last event, which opened the scope, so it can end it
# fields of a session tuple: owner ('A', 'B', 'T' a record in the table, 'X' orphaned, None not created), connected,
# the server queue, the messages sent since the connection (a tuple only if continuations can be unseeded, else a
# flag), whether the Session object of the owner continues a record, whether the record (or the Session object) has
# the duplicate checkers of the closed Session (seeded)
(S_OWNER, S_CONN, S_PEND, S_UNA, S_CONT, S_SEED) = range(6)

MARKER = -1  # a relay marker in the mailbox of A
CLOSE = -2  # td_api::close in the mailbox of A


def new_instance(iid):
    return (False, False, False, 0, frozenset(), 0, frozenset(), 0, frozenset(), 0, frozenset(), 0, True, -1, False,
            False, (), frozenset(), frozenset(), 0, (), False, (), iid, False, 0, True, (), 0, False, False, frozenset())


# The explorer keeps a state as one packed int: the indexes of its parts, PART_BITS bits each. A part (the sessions, A, B,
# the relay, the guard, the bot, the rest) is kept once in _PARTS, _INDEX is its index: most steps change one part of a
# state, so the states share the parts. The encoding is exact: equal states have equal ints and different states have
# different ints (no hash of a state is compared without the state, so there are no collisions).
PART_BITS = 24
PART_MASK = (1 << PART_BITS) - 1
(P_SESS, P_A, P_B, P_RELAY, P_GUARD, P_BOT, P_REST) = [k * PART_BITS for k in range(7)]
_PARTS = []
_INDEX = {}


def part_index(part):
    index = _INDEX.get(part)
    if index is None:
        index = _INDEX[part] = len(_PARTS)
        assert index <= PART_MASK
        _PARTS.append(part)
    return index


def unpack(key):
    """The state tuple of a packed state."""
    pa, pb, created, fl, dual, start = _PARTS[key >> P_REST]
    return (pa, pb, created, _PARTS[key & PART_MASK], _PARTS[(key >> P_A) & PART_MASK],
            _PARTS[(key >> P_B) & PART_MASK], _PARTS[(key >> P_RELAY) & PART_MASK],
            _PARTS[(key >> P_GUARD) & PART_MASK], _PARTS[(key >> P_BOT) & PART_MASK], fl, dual, start, key)


# the parts of a state in a W: (name, the field of the state tuple, the shift in the packed state)
W_PARTS = (('sess', F_SESS, P_SESS), ('A', F_A, P_A), ('B', F_B, P_B), ('relay', F_RELAY, P_RELAY),
           ('guard', F_GUARD, P_GUARD), ('bot', F_BOT, P_BOT))
W_FIELDS = {name: field for name, field, _ in W_PARTS}


class W:
    """A mutable working copy of a state for one step; a part (sess, A, B, relay, guard, bot) is a list, which is copied
    from the state at its first use in the step."""

    def __init__(self, st):
        self.st = st
        self.pa, self.pb, self.created, _, _, _, _, _, _, self.fl, self.dual, self.S, _ = st

    def __getattr__(self, name):
        part = self.st[W_FIELDS[name]]
        copy = [list(s) for s in part] if name == 'sess' else list(part)
        setattr(self, name, copy)
        return copy

    def freeze(self):
        """The packed state (see _PARTS); a part, which the step didn't change, keeps its index."""
        st = self.st
        old = st[F_KEY]
        used = self.__dict__
        key = part_index((self.pa, self.pb, self.created, self.fl, self.dual, self.S)) << P_REST
        for name, field, shift in W_PARTS:
            part = used.get(name)
            if part is None:
                part = st[field]
            else:
                part = tuple([tuple(s) for s in part]) if name == 'sess' else tuple(part)
            if old is not None and part == st[field]:
                key |= old & (PART_MASK << shift)
            else:
                key |= part_index(part) << shift
        return key

    def inst(self, who):
        return self.A if who == 'A' else self.B

    def has(self, flag):
        return flag in self.fl

    def set(self, flag):
        self.fl = self.fl | {flag}

    def clear(self, flag):
        self.fl = self.fl - {flag}


class Model:
    def __init__(self, items, design='rc2', mutations=(), variants=(), atomic_gd=True, sessions=2, duprouting=False,
                 bfail=False, toolong=False, lifetime=True, attribute=False, replaced=False):
        assert design in DESIGNS
        for m in mutations:
            assert m in MUTATIONS, m
        for v in variants:
            assert v in VARIANTS, v
        self.items = list(items)
        self.design = design
        self.rc2 = design == 'rc2'
        self.mut = frozenset(mutations)
        self.var = frozenset(variants)
        self.atomic = atomic_gd
        self.nsess = sessions  # main sessions of A: S0 (#0), S1, ...
        self.sb = sessions  # index of Sb: a new #0 of B (v10.3.5, or a mutation)
        self.names = ['S%d' % k for k in range(sessions)] + ['Sb']
        self.duprouting = duprouting
        self.bfail = bfail
        # updatesTooLong to A in Pausing: a getDifference of A with nothing held (non-atomic getDifference only)
        self.toolong = toolong and not atomic_gd
        # continuations without seeded duplicate checkers make the acknowledged prefix matter
        self.unseeded = not self.rc2 or 'no_seed' in self.mut
        # K4: the always-on queued bit of the server for messages of channels and versions of edits
        self.qball = 'queued_bit_all' in self.var or (self.rc2 and 'queued_bit_common_only' not in self.mut)
        # K2: B copies the pushes of its sessions to the relay until it is normal, so that its second attempt gets them
        self.b_relays = self.rc2 and 'bfail_seeded_no_relay' not in self.mut and 'bfail_unseeded' not in self.var
        # the messages sent since the connection are tracked as a tuple, if some continuation can be unseeded
        self.track = self.unseeded or (bfail and 'bfail_unseeded' in self.var)
        self.relay_only = self.rc2 and 'a_relay_only' in self.var
        # the lifetime of A, a logged emergency transition, which a configuration can leave out to prove the gate
        self.lifetime = lifetime
        # the cause of a loss of an update in a container with a seq, which an instance dropped as old: 'rc2', if a
        # getDifference, which passed the container, was forced by RC2 (a continuation of B) or ended in the switch (A
        # from the start of the relay, B until it continued or replaced every session), else 'gap' (normal work: the race
        # of vanilla TDLib); the lost item is reported as <item>@<cause> (flags of the state, so it costs states)
        self.attribute = attribute
        # one session of A, which B can't continue: its #k isn't handed over, because it failed at the close of A, or the
        # server refuses its continuation (also of #0), while nothing is parked in it; B opens a new session instead,
        # which continues nothing, at any time after it
        self.replaced = replaced
        self.kind, self.seqt, self.num = [], [], []
        counters = {}
        for name in self.items:
            k = name.rstrip('0123456789')
            assert k in ('m', 'e', 'c', 'u', 'cs', 'us', 'q', 'ch', 'r'), name
            t = {'m': 'p', 'e': 'p', 'c': 'z', 'u': 'z', 'cs': 's', 'us': 's', 'q': 'q', 'ch': 'h', 'r': 'p'}[k]
            counters[t] = counters.get(t, 0) + 1
            self.kind.append(k)
            self.seqt.append(t)
            self.num.append(counters[t])
        # the newest number of every sequence by the number of created items
        self.tops = {t: [max([self.num[x] for x in range(n) if self.seqt[x] == t], default=0)
                         for n in range(len(self.items) + 1)] for t in 'pqshz'}
        ms = [i for i, k in enumerate(self.kind) if k == 'm']
        self.m1 = ms[0] if ms else None
        # the message, which an item loads when it is handled: the second message replies to the first one, a callback
        # query targets the first message, if it was created before
        self.target = [None] * len(self.items)
        if len(ms) >= 2:
            self.target[ms[1]] = ms[0]
        for i, k in enumerate(self.kind):
            if k in ('c', 'cs') and self.m1 is not None and self.m1 < i:
                self.target[i] = self.m1
        if any(k == 'e' for k in self.kind):
            assert self.m1 is not None and self.m1 < self.kind.index('e'), 'an edit needs its message before it'
        self.visited = set()

    # ------------------------------------------------------------------ helpers
    def cell(self, w, machine, state, event, effect):
        self.visited.add((machine, state, event, effect))

    @property
    def cov(self):
        """The visited cells of the matrix: (machine, state, event) -> effects."""
        cov = {}
        for machine, state, event, effect in self.visited:
            cov.setdefault((machine, state, event), set()).add(effect)
        return cov

    def sigma(self, s, k):
        owner, conn = s[S_OWNER], s[S_CONN]
        if owner == 'A':
            return 'A_CONN' if conn else 'A_DISC'
        if owner == 'B':
            return 'B_CONN' if conn else 'B_DISC'
        if owner == 'T':
            return 'HANDED'
        if owner == 'X':
            return 'ORPHAN'
        return 'NONE'

    def scell(self, w, k, event, effect):
        if k == self.sb:
            return
        self.cell(w, 'sigma0' if k == 0 else 'sigmak', self.sigma(w.sess[k], k), event, effect)

    def server_top(self, w, t):
        return self.tops[t][w.created]

    def deliverable_items(self, w):
        return w.created

    # ------------------------------------------------------------------ delivery to getUpdates (the server guard)
    def hd_active(self, w):
        return w.guard[0] or bool(w.guard[1])

    def hd_dup(self, w, iid, key, can_remember):
        """HandoverDedup::is_duplicate (telegram-bot-api/Handover.cpp): a copy of the other instance is skipped once."""
        entries = w.guard[1]
        found = None
        for e in entries:
            if e[0] == key:
                found = e
                break
        if found is not None:
            if found[1] == iid:
                return False
            if 'guard_forgets_other_instance' in self.mut:
                if w.guard[0] and can_remember:
                    w.guard[1] = (entries - {found}) | {(key, iid)}
                return False
            if not (key[0] == 'u' and w.guard[0] and 'content_keys_kept' in self.var):
                w.guard[1] = entries - {found}
            return True
        if w.guard[0] and can_remember:
            w.guard[1] = entries | {(key, iid)}
        return False

    def count(self, w, x, version=None, who=None):
        counts = list(w.bot[0])
        counts[x] = min(counts[x] + 1, 3)
        w.bot[0] = tuple(counts)
        if version is not None:
            if version < w.bot[1]:
                # an older version of the message after a newer one, delivered by the same or by the other instance
                if w.bot[3] == who:
                    w.bot[2] = True
                else:
                    w.bot[4] = True
            if version > w.bot[1]:
                w.bot[1] = version
                w.bot[3] = who

    def client_buffers(self, w, who, kind, x, version=0):
        """The Client keeps the update of TDLib until it is authorized (Client::on_update, pending_updates_)."""
        i = w.inst(who)
        if i[I_AUTH]:
            return False
        i[I_CBUF] = i[I_CBUF] + ((kind, x, version),)
        return True

    def authorize(self, w, who):
        """The Client is authorized and handles the updates of TDLib, which it kept."""
        i = w.inst(who)
        i[I_AUTH] = True
        buffered = i[I_CBUF]
        i[I_CBUF] = ()
        for kind, x, version in buffered:
            if kind == 'm':
                self.deliver_message(w, who, x, version)
            elif kind == 'e':
                self.deliver_edit(w, who, x)
            elif kind == 'u':
                self.deliver_unsequenced(w, who, x, False)
            else:
                self.deliver_qts(w, who, x)

    def deliver_message(self, w, who, x, version=None):
        i = w.inst(who)
        if version is None:
            version = i[I_VER] if x == self.m1 else 0
            if self.client_buffers(w, who, 'm', x, version):
                return 'buffered'
        if x == self.m1 and 'newest_version_guard' in self.var and version < w.bot[1]:
            return 'older_version'
        if self.not_delivering(w, who):
            return 'relay_only'
        bit = self.kind[x] in ('m', 'r') or self.qball
        already = bit and x in w.guard[2]
        if self.hd_active(w) and self.hd_dup(w, i[I_ID], ('m', x, version), not already):
            return 'dedup'
        if already:
            return 'already_queued'
        self.count(w, x, version if x == self.m1 else None, i[I_ID])
        if bit:
            w.guard[2] = w.guard[2] | {x}
        return 'queued'

    def deliver_edit(self, w, who, x):
        i = w.inst(who)
        if self.client_buffers(w, who, 'e', x):
            return 'buffered'
        if self.not_delivering(w, who):
            return 'relay_only'
        already = self.qball and x in w.guard[2]
        if self.hd_active(w) and self.hd_dup(w, i[I_ID], ('m', self.m1, 1), not already):
            return 'dedup'
        if already:
            return 'already_queued'
        self.count(w, x, 1, i[I_ID])
        if self.qball:
            w.guard[2] = w.guard[2] | {x}
        return 'queued'

    def deliver_unsequenced(self, w, who, x, in_td=True):
        i = w.inst(who)
        if in_td:
            if self.target[x] is not None:
                i[I_LOADED] = i[I_LOADED] | {self.target[x]}
            if self.client_buffers(w, who, 'u', x):
                return 'buffered'
        if self.not_delivering(w, who):
            return 'relay_only'
        if self.kind[x] in ('c', 'cs'):
            if x in w.guard[3]:
                return 'repeat'
            self.count(w, x)
            w.guard[3] = w.guard[3] | {x}
            return 'queued'
        if self.hd_active(w) and self.hd_dup(w, i[I_ID], ('u', x), True):
            return 'dedup'
        self.count(w, x)
        return 'queued'

    def not_delivering(self, w, who):
        # P18: A only copies after the commit (not after a cancel, which never commits)
        return self.relay_only and who == 'A' and w.has('committed')

    def deliver_qts(self, w, who, x):
        if self.client_buffers(w, who, 'q', x):
            return 'buffered'
        if who == 'A' and w.A[I_RETIRED]:
            if w.has('committed'):
                return 'dropped_retired'
            w.A[I_QBUF] = w.A[I_QBUF] + (x,)  # the Client keeps updates after the cut until the commit or the cancel
            return 'buffered'
        self.count(w, x)
        return 'queued'

    # ------------------------------------------------------------------ TDLib: UpdatesManager and MessagesManager
    def apply_new(self, w, who, x):
        """An update applied in order, or returned by getDifference."""
        i = w.inst(who)
        k = self.kind[x]
        if k in ('m', 'ch', 'r'):
            if self.target[x] is not None:
                i[I_LOADED] = i[I_LOADED] | {self.target[x]}
            if x not in i[I_SENT]:
                i[I_SENT] = i[I_SENT] | {x}
                self.deliver_message(w, who, x)
        elif k == 'e':
            i[I_VER] = 1
            i[I_SENT] = i[I_SENT] | {x}
            self.deliver_edit(w, who, x)
        elif k == 'q':
            self.deliver_qts(w, who, x)

    def skip_old(self, w, who, x):
        """An update with PTS up to the current one: 0005 of v10.3.5, or the identity rule I5 of RC2."""
        i = w.inst(who)
        k = self.kind[x]
        if who == 'B' and self.num[x] <= i[I_S] and k != 'ch':
            le_s = True
        else:
            le_s = False
        if not self.rc2 or 'old_rule' in self.mut:
            if k == 'ch' and not self.rc2:
                return 'drop_old_channel'
            if k == 'e' and not self.rc2:
                return 'drop_old_edit'
            if k in ('m', 'e', 'r'):
                if i[I_GDSTART] < 0:
                    return 'drop_early'
                if self.num[x] <= i[I_GDSTART]:
                    return 'drop_start'
        if le_s:
            if 's_rule_successor' in self.mut:
                self.cell(w, 'B', w.pb, 'skip_le_S', 'S_rule')
                return 'drop_s_rule'
            self.cell(w, 'B', w.pb, 'skip_le_S', 'I5')
        known = i[I_SENT]
        if (not self.rc2 or 'identity_uses_have_message' in self.mut or 'old_rule' in self.mut) and k != 'e':
            known = known | i[I_LOADED]
        if k == 'e':
            if 'identity_ignores_edit_date' in self.mut:
                if self.m1 in (i[I_SENT] | i[I_LOADED]) or x in i[I_SENT]:
                    return 'known'
            elif i[I_VER] >= 1:
                return 'known'
            i[I_VER] = 1
            i[I_SENT] = i[I_SENT] | {x}
            self.deliver_edit(w, who, x)
            return 'deliver'
        if x in known:
            return 'known'
        if self.target[x] is not None:
            i[I_LOADED] = i[I_LOADED] | {self.target[x]}
        i[I_SENT] = i[I_SENT] | {x}
        self.deliver_message(w, who, x)
        return 'deliver'

    def old_seq(self, w, who, x, src):
        """A container with a seq up to the current one: vanilla TDLib drops its unsequenced updates; RC2 (I6) handles
        them in its scope, if a getDifference passed the container and the instance never received it, whatever session
        it comes from (the variant i6_vanilla_in_normal stops that in the normal phase of B, as the cell of 6.4 says)."""
        i = w.inst(who)
        if self.rc2 and 'oldseq_dropped' not in self.mut:
            vanilla_b5 = who == 'B' and w.pb == 'B5' and 'i6_vanilla_in_normal' in self.var
            in_scope = i[I_OSLNEED] or self.num[x] <= i[I_OSL] or 'i6_always' in self.var
            if 'i6_only_continued_sessions' in self.mut:
                in_scope = in_scope and (src == 'relay' or isinstance(src, int))
            passed = x in i[I_PASS] or 'i6_received_again' in self.mut
            if 'oldseq_unrestricted' in self.mut or (in_scope and passed and not vanilla_b5):
                i[I_PASS] = i[I_PASS] - {x}
                if who == 'B':
                    self.cell(w, 'B', w.pb, 'old_seq', 'process')
                self.deliver_unsequenced(w, who, x)
                return
        if who == 'B':
            self.cell(w, 'B', w.pb, 'old_seq', 'drop')
        if self.attribute:
            cause = 'rc2' if ('rc2after', who, x) in w.fl else 'gap'
            if ('dropped', x, 'rc2') not in w.fl:
                w.fl = w.fl - {('dropped', x, 'gap')}
                w.set(('dropped', x, cause))

    def rc2_force(self, w, who):
        """A getDifference, which RC2 forces: updatesTooLong of a continued session of B."""
        w.inst(who)[I_FORCED] = True
        if self.attribute:
            w.set(('rc2force', who))

    def gd_requested(self, w, who):
        """The request of a getDifference: it is RC2's, if only a force of RC2 needs it (no gap, not the first one)."""
        if not self.attribute:
            return
        i = w.inst(who)
        if ('rc2force', who) in w.fl:
            w.clear(('rc2force', who))
            if not (i[I_HELD] or i[I_QHELD] or i[I_SHELD] or not i[I_GDDONE]):
                w.set(('rc2run', who))

    def relay_on(self, w, who):
        """The relay keeps the scope of I6 open: in A from its start until a cancel, in B from its start until the server
        stops it right before the resize."""
        if 'i6_ends_during_relay' in self.mut:
            return False
        return (w.relay[0] and w.pa != 'C') if who == 'A' else w.pb in ('B1', 'B2', 'B3')

    def in_switch(self, w, who):
        if who == 'A':
            return w.pa in ('A2', 'A3', 'A4', 'A5', 'A6')
        return (w.pb in ('B1', 'B2', 'B3') or any(s[S_OWNER] == 'T' for s in w.sess[1:self.nsess]) or
                any(('replace', k) in w.fl for k in range(self.nsess)))

    def open_scope(self, w, who):
        """The start of the relay, a continuation of a session (UpdatesManager::on_continued_session) or a new session of
        B in place of one, which it doesn't continue (on_new_main_session): from now on the updates without a sequence
        of every container, which a getDifference passed, are handled, until a getDifference requested after the last of
        these events is answered without the relay; its seq is the limit from then on."""
        if not self.rc2:
            return
        i = w.inst(who)
        if 'i6_limit_at_continuation' in self.mut:
            i[I_OSL] = i[I_SEQ]
            return
        i[I_OSLNEED] = True
        i[I_OSLARM] = False

    def process_held(self, w, who):
        i = w.inst(who)
        while True:
            nxt = None
            for h in i[I_HELD]:
                if self.num[h] == i[I_PTS] + 1:
                    nxt = h
                    break
            if nxt is None:
                break
            i[I_HELD] = i[I_HELD] - {nxt}
            i[I_PTS] += 1
            self.apply_new(w, who, nxt)
        while True:
            nxt = None
            for h in i[I_QHELD]:
                if self.num[h] == i[I_QTS] + 1:
                    nxt = h
                    break
            if nxt is None:
                break
            i[I_QHELD] = i[I_QHELD] - {nxt}
            i[I_QTS] += 1
            self.apply_new(w, who, nxt)
        while True:
            nxt = None
            for h in i[I_SHELD]:
                if self.num[h[0]] == i[I_SEQ] + 1:
                    nxt = h
                    break
            if nxt is None:
                break
            i[I_SHELD] = i[I_SHELD] - {nxt}
            i[I_SEQ] += 1
            self.deliver_unsequenced(w, who, nxt[0])
        while True:
            nxt = None
            for h in i[I_CHHELD]:
                if self.num[h] == i[I_CHPTS] + 1:
                    nxt = h
                    break
            if nxt is None:
                break
            i[I_CHHELD] = i[I_CHHELD] - {nxt}
            i[I_CHPTS] += 1
            self.apply_new(w, who, nxt)

    def receive(self, w, who, x, src):
        """An update parsed by a Session (src 'own', or the index of a continued session) or a relay copy (src 'relay')
        reaches UpdatesManager."""
        i = w.inst(who)
        t = self.seqt[x]
        n = self.num[x]
        if t != 'h' and i[I_GD]:
            if who == 'B' and i[I_GDFIRST] and 'successor_drops_postponed' in self.mut:
                return
            i[I_POST] = i[I_POST] + ((x, src),)
            return
        if t == 'p':
            if n == i[I_PTS] + 1:
                i[I_PTS] = n
                self.apply_new(w, who, x)
                self.process_held(w, who)
            elif n > i[I_PTS] + 1:
                i[I_HELD] = i[I_HELD] | {x}
                if who == 'A':
                    self.cell(w, 'A', w.pa, 'E3', 'o')
            else:
                self.skip_old(w, who, x)
        elif t == 'q':
            if n == i[I_QTS] + 1:
                i[I_QTS] = n
                self.apply_new(w, who, x)
                self.process_held(w, who)
            elif n > i[I_QTS] + 1:
                i[I_QHELD] = i[I_QHELD] | {x}
                if who == 'A':
                    self.cell(w, 'A', w.pa, 'E3', 'o')
        elif t == 'z':
            self.deliver_unsequenced(w, who, x)
        elif t == 's':
            if n == i[I_SEQ] + 1:
                i[I_SEQ] = n
                self.deliver_unsequenced(w, who, x)
                self.process_held(w, who)
            elif n > i[I_SEQ] + 1:
                i[I_SHELD] = i[I_SHELD] | {(x, src)}
                if who == 'A':
                    self.cell(w, 'A', w.pa, 'E3', 'o')
            else:
                self.old_seq(w, who, x, src)
        else:
            if n == i[I_CHPTS] + 1:
                i[I_CHPTS] = n
                self.apply_new(w, who, x)
                self.process_held(w, who)
            elif n > i[I_CHPTS] + 1:
                i[I_CHHELD] = i[I_CHHELD] | {x}
                if who == 'A':
                    self.cell(w, 'A', w.pa, 'E3', 'o')
            else:
                self.skip_old(w, who, x)

    def holds_nothing(self, i):
        return not (i[I_HELD] or i[I_QHELD] or i[I_SHELD] or i[I_CHHELD] or i[I_POST])

    def needs_gd(self, i):
        return (i[I_ALIVE] and i[I_ONLINE] and not i[I_CLOSED] and not i[I_GD] and
                (i[I_HELD] or i[I_QHELD] or i[I_SHELD] or not i[I_GDDONE] or i[I_FORCED]))

    def gd_candidates(self, created, i):
        return [x for x in range(created) if self.seqt[x] == 'p' and self.num[x] > i[I_PTS]]

    def difference(self, w, who, omit, start):
        """The answer of updates.getDifference: every PTS update after the PTS of the caller except the omitted ones,
        every QTS update after its QTS (R2), the current seq; then the held and the postponed updates are handled."""
        i = w.inst(who)
        i[I_GDSTART] = start
        for x in self.gd_candidates(w.created, i):
            if x not in omit:
                self.apply_new(w, who, x)
        i[I_PTS] = max(i[I_PTS], self.server_top(w, 'p'))
        for x in range(w.created):
            if self.seqt[x] == 'q' and self.num[x] > i[I_QTS]:
                self.apply_new(w, who, x)
        i[I_QTS] = max(i[I_QTS], self.server_top(w, 'q'))
        passed = frozenset(x for x in range(w.created) if self.seqt[x] == 's' and self.num[x] > i[I_SEQ])
        if self.rc2 and ('i6_passed_in_scope_only' not in self.mut or i[I_OSLNEED]):
            i[I_PASS] = i[I_PASS] | passed
        i[I_SEQ] = max(i[I_SEQ], self.server_top(w, 's'))
        if self.attribute and (('rc2run', who) in w.fl or self.in_switch(w, who)):
            for x in passed:
                w.set(('rc2after', who, x))
        w.clear(('rc2run', who))
        if i[I_OSLNEED] and (self.atomic or i[I_OSLARM]) and not self.relay_on(w, who):
            i[I_OSL] = i[I_SEQ]
            i[I_OSLNEED] = False
            i[I_OSLARM] = False
        was_first = not i[I_GDDONE]
        i[I_GD] = 0
        i[I_GDDONE] = True
        i[I_GDFIRST] = False
        i[I_FORCED] = False
        if self.attribute:
            w.clear(('rc2force', who))
        if i[I_OSLNEED] and not self.atomic and not i[I_OSLARM] and 'getdifference_repeated' in self.var:
            i[I_FORCED] = True
        held = sorted(i[I_HELD], key=lambda h: self.num[h])
        i[I_HELD] = frozenset()
        for h in held:
            self.receive(w, who, h, 'own')
        qheld = sorted(i[I_QHELD], key=lambda h: self.num[h])
        i[I_QHELD] = frozenset()
        for h in qheld:
            if self.num[h] > i[I_QTS]:
                self.receive(w, who, h, 'own')
        sheld = sorted(i[I_SHELD], key=lambda h: self.num[h[0]])
        i[I_SHELD] = frozenset()
        for h, src in sheld:
            self.receive(w, who, h, src)
        post = i[I_POST]
        i[I_POST] = ()
        for x, src in post:
            self.receive(w, who, x, src)
        if who == 'B' and was_first and w.pb == 'B2':
            w.pb = 'B3'

    # ------------------------------------------------------------------ sessions
    def connect(self, w, k, who, cont, split=None):
        """A connection of a session: the server re-sends the unacknowledged messages (R1). The same Session object or a
        seeded continuation drops them by their msg_id; an unseeded continuation handles the unacknowledged suffix
        after the acknowledged prefix of length split."""
        s = w.sess[k]
        if s[S_CONN] and s[S_OWNER] not in (None, who):
            self.scell(w, k, 'second_conn', 'violation')
        s[S_OWNER] = who
        s[S_CONN] = True
        s[S_CONT] = cont
        if self.track:
            una = s[S_UNA]
            if split is not None:
                s[S_PEND] = una[split:] + s[S_PEND]
            elif una and who == 'B' and not self.unseeded:
                self.cell(w, 'B', w.pb, 'repeat0' if k in (0, self.sb) else 'repeatk', 'seen_drop')
            s[S_UNA] = ()
            s[S_SEED] = True  # the Session object has the duplicate checkers of what it receives
        else:
            if s[S_UNA] and who == 'B':
                self.cell(w, 'B', w.pb, 'repeat0' if k in (0, self.sb) else 'repeatk', 'seen_drop')
            s[S_UNA] = False

    def splits(self, w, k):
        if self.unseeded or (self.track and not w.sess[k][S_SEED]):
            return list(range(len(w.sess[k][S_UNA]) + 1))
        return [None]

    def disconnect(self, w, k):
        w.sess[k][S_CONN] = False

    def hand_over(self, w, k, seeded=True):
        s = w.sess[k]
        s[S_OWNER] = 'T'
        s[S_CONN] = False
        s[S_CONT] = False
        s[S_SEED] = seeded

    # ------------------------------------------------------------------ exploration
    def initial(self):
        sess = []
        for k in range(self.nsess):
            sess.append(('A', True, (), () if self.track else False, False, True))
        sess.append((None, False, (), () if self.track else False, False, True))
        a = list(new_instance('A'))
        a[I_ALIVE] = True
        a[I_ONLINE] = True
        a[I_GDSTART] = 0  # A has run getDifference long ago
        b = new_instance('B')
        guard = (False, frozenset(), frozenset(), frozenset())
        # the relay: on, the journal, the read position (a set of read indexes if not FIFO), B subscribed, the indexes
        # B never gets (subscribe_not_atomic), the length of the journal taken before B became the consumer or -1
        relay = (False, (), frozenset() if 'relay_not_fifo' in self.mut else 0, False, frozenset(), -1)
        # delivery counts, the newest version of the first message delivered, a rollback by the same instance, the
        # instance, which delivered the newest version, a rollback by the other instance
        bot = (tuple([0] * len(self.items)), 0, False, None, False)
        return ('A0', 'B0', 0, tuple(sess), tuple(a), b, relay, guard, bot, frozenset(), (), None, None)

    def successors(self, st):
        out = []
        pa = st[F_PA]
        if 'end' in st[F_FL] or 'emergency' in st[F_FL]:
            return out
        sess = st[F_SESS]
        # creation and routing of the next item
        if st[F_CREATED] < len(self.items) and self.kind[st[F_CREATED]] == 'r':
            # an update in the result of a request of the instance, which serves requests: no push to any session
            x = st[F_CREATED]
            for who in self.request_servers(st):
                w = W(st)
                w.created += 1
                self.receive(w, who, x, 'result')
                out.append(('create %s in a result of a request of %s' % (self.items[x], who), w.freeze()))
        elif st[F_CREATED] < len(self.items):
            x = st[F_CREATED]
            routed = [k for k in range(len(sess)) if sess[k][S_OWNER] is not None]
            for k in routed:
                w = W(st)
                self.scell(w, k, 'push', {'A_CONN': 'to_A', 'A_DISC': 'park', 'HANDED': 'park', 'B_CONN': 'to_B',
                                          'B_DISC': 'park', 'ORPHAN': 'park'}[self.sigma(w.sess[k], k)])
                w.created += 1
                w.sess[k][S_PEND] = w.sess[k][S_PEND] + (x,)
                out.append(('create %s->%s' % (self.items[x], self.names[k]), w.freeze()))
            if self.duprouting and self.kind[x] in ('u', 'us'):
                for k1, k2 in combinations(routed, 2):
                    w = W(st)
                    owners = ''.join(sorted(w.sess[k][S_OWNER] for k in (k1, k2)))
                    normal = w.pa in ('A0', 'C') or (w.pa == 'A7' and w.pb == 'B5')
                    w.created += 1
                    for k in (k1, k2):
                        w.sess[k][S_PEND] = w.sess[k][S_PEND] + (x,)
                    w.dual = w.dual + ((x, ('normal-' if normal else 'switch-') + owners),)
                    out.append(('create %s->%s+%s' % (self.items[x], self.names[k1], self.names[k2]), w.freeze()))
        # deliveries on connected sessions
        for k in range(len(sess)):
            s = sess[k]
            if s[S_CONN] and s[S_PEND]:
                w = W(st)
                label = self.deliver(w, k)
                out.append((label, w.freeze()))
        # A handles its mailbox
        a = st[F_A]
        if a[I_ALIVE] and not a[I_CLOSED] and a[I_MBOX]:
            w = W(st)
            label = self.a_dequeue(w)
            out.append((label, w.freeze()))
        # B handles relay copies
        b = st[F_B]
        relay = st[F_RELAY]
        if b[I_ALIVE] and relay[3]:
            limit = len(relay[1]) if relay[5] < 0 else relay[5]
            if 'relay_not_fifo' in self.mut:
                for idx in range(limit):
                    if idx not in relay[2]:
                        w = W(st)
                        w.relay[2] = w.relay[2] | {idx}
                        x, prod = relay[1][idx]
                        if prod == b[I_ID]:
                            out.append(('B skips its own copy of %s' % self.items[x], w.freeze()))
                            continue
                        self.cell(w, 'B', w.pb, 'relay', 'process')
                        self.receive(w, 'B', x, 'relay')
                        out.append(('B handles relay copy %d of %s' % (idx, self.items[x]), w.freeze()))
            elif relay[2] < limit:
                w = W(st)
                x, prod = relay[1][relay[2]]
                w.relay[2] += 1
                if relay[2] in relay[4]:
                    out.append(('B never gets the relay copy of %s' % self.items[x], w.freeze()))
                elif prod == b[I_ID]:
                    out.append(('B skips its own copy of %s' % self.items[x], w.freeze()))
                else:
                    self.cell(w, 'B', w.pb, 'relay', 'process')
                    self.receive(w, 'B', x, 'relay')
                    out.append(('B handles relay copy of %s' % self.items[x], w.freeze()))
        # getDifference of both instances
        for who in ('A', 'B'):
            i = st[F_A] if who == 'A' else st[F_B]
            if who == 'B' and ('replace', 0) in st[F_FL]:
                continue  # its only session is refused: no request is sent, before it is created anew
            if self.needs_gd(i):
                if self.atomic:
                    cands = self.gd_candidates(st[F_CREATED], i)
                    for r in range(len(cands) + 1):
                        for omit in combinations(cands, r):
                            w = W(st)
                            if who == 'A':
                                self.cell(w, 'A', w.pa, 'E4', 'o')
                            self.gd_requested(w, who)
                            self.difference(w, who, set(omit), w.inst(who)[I_PTS])
                            out.append(('%s getDifference omitting %s' % (who, ','.join(self.items[o] for o in omit)
                                                                           or '-'), w.freeze()))
                else:
                    w = W(st)
                    j = w.inst(who)
                    self.gd_requested(w, who)
                    j[I_GD] = 1
                    j[I_GDFIRST] = not j[I_GDDONE]
                    j[I_GDSTART] = j[I_PTS]
                    j[I_OSLARM] = j[I_OSLNEED]
                    out.append(('%s getDifference request from %d' % (who, j[I_PTS]), w.freeze()))
            if not self.atomic and i[I_ALIVE] and i[I_GD]:
                if i[I_CLOSED]:
                    w = W(st)
                    w.inst(who)[I_GD] = 0
                    self.cell(w, 'A', w.pa, 'E4', 'drop')
                    out.append(('%s drops the result of getDifference after the close' % who, w.freeze()))
                elif i[I_ONLINE]:
                    cands = self.gd_candidates(st[F_CREATED], i)
                    for r in range(len(cands) + 1):
                        for omit in combinations(cands, r):
                            w = W(st)
                            if who == 'A':
                                self.cell(w, 'A', w.pa, 'E4', 'o')
                            self.difference(w, who, set(omit), w.inst(who)[I_GDSTART])
                            out.append(('%s getDifference answer omitting %s' % (
                                who, ','.join(self.items[o] for o in omit) or '-'), w.freeze()))
            # channel difference: atomic
            if i[I_ALIVE] and i[I_ONLINE] and not i[I_CLOSED] and i[I_CHHELD]:
                cands = [x for x in range(st[F_CREATED]) if self.seqt[x] == 'h' and self.num[x] > i[I_CHPTS]]
                for r in range(len(cands) + 1):
                    for omit in combinations(cands, r):
                        w = W(st)
                        self.channel_difference(w, who, set(omit))
                        out.append(('%s getChannelDifference omitting %s' % (
                            who, ','.join(self.items[o] for o in omit) or '-'), w.freeze()))
        # the steps of the switch
        for label, nst in self.phase_steps(st):
            out.append((label, nst))
        return out

    def request_servers(self, st):
        out = []
        a, b = st[F_A], st[F_B]
        # A serves requests until its gate closes it; during the cut its requests are delayed (the pause waited for them)
        if (a[I_ALIVE] and a[I_ONLINE] and not a[I_CLOSED] and st[F_PA] in ('A0', 'A1', 'A2', 'A4', 'A5', 'C') and
                CLOSE not in [e[0] for e in a[I_MBOX]]):
            out.append('A')
        if b[I_ALIVE] and b[I_ONLINE] and b[I_AUTH] and st[F_PB] in ('B2', 'B3', 'B4', 'B5'):
            out.append('B')
        return out

    def channel_difference(self, w, who, omit):
        i = w.inst(who)
        for x in range(w.created):
            if self.seqt[x] == 'h' and self.num[x] > i[I_CHPTS] and x not in omit:
                self.apply_new(w, who, x)
        i[I_CHPTS] = max(i[I_CHPTS], self.server_top(w, 'h'))
        held = sorted(i[I_CHHELD], key=lambda h: self.num[h])
        i[I_CHHELD] = frozenset()
        for h in held:
            self.receive(w, who, h, 'own')

    def deliver(self, w, k):
        s = w.sess[k]
        x = s[S_PEND][0]
        s[S_PEND] = s[S_PEND][1:]
        if self.track:
            s[S_UNA] = s[S_UNA] + (x,)
        else:
            s[S_UNA] = True
        owner = s[S_OWNER]
        src = k if s[S_CONT] else 'own'
        if owner == 'A':
            copy = w.relay[0] and 'relay_after_enqueue' not in self.mut
            queued = not w.A[I_CLOSED] and CLOSE not in [e[0] for e in w.A[I_MBOX]]
            if copy:
                w.relay[1] = w.relay[1] + ((x, 'A'),)
                self.cell(w, 'B', w.pb, 'relay_publish', 'buffer' if not w.relay[3] or w.relay[5] >= 0 else 'direct')
            if queued:
                w.A[I_MBOX] = w.A[I_MBOX] + ((x, src),)
            effect = ('o+k' if copy else 'o') if queued else ('k' if copy else 'drop')
            self.cell(w, 'A', w.pa, 'E2' if k == 0 else 'E1', effect)
            return 'deliver %s on %s to A' % (self.items[x], self.names[k])
        self.cell(w, 'B', w.pb, 'push0' if k in (0, self.sb) else 'pushk', 'process')
        if self.b_relays and w.pb in ('B1', 'B2', 'B3', 'B4'):
            # K2: the successor copies its pushes too, until it is normal; it skips its own copies
            w.relay[1] = w.relay[1] + ((x, w.B[I_ID]),)
            self.cell(w, 'B', w.pb, 'own_publish', 'copy')
        self.receive(w, 'B', x, src)
        return 'deliver %s on %s to B' % (self.items[x], self.names[k])

    def a_dequeue(self, w):
        x, src = w.A[I_MBOX][0]
        w.A[I_MBOX] = w.A[I_MBOX][1:]
        if x == MARKER:
            self.cell(w, 'A', w.pa, 'E5', 'count' if w.relay[0] else 'none')
            return 'A handles a relay marker'
        if x == CLOSE:
            w.A[I_CLOSED] = True
            w.A[I_MBOX] = ()
            return 'A starts to close Td (close flag)'
        if 'relay_after_enqueue' in self.mut and w.relay[0]:
            w.relay[1] = w.relay[1] + ((x, 'A'),)
            self.cell(w, 'B', w.pb, 'relay_publish', 'buffer' if not w.relay[3] or w.relay[5] >= 0 else 'direct')
        self.receive(w, 'A', x, src)
        return 'A handles %s' % self.items[x]

    # ------------------------------------------------------------------ the switch
    def phase_steps(self, st):
        if self.rc2:
            return self.rc2_steps(st)
        return self.old_steps(st)

    def step(self, st, label, fn, *args):
        w = W(st)
        res = fn(w, *args)
        if res is False:
            return []
        return [(label, w.freeze())]

    def all_created(self, st):
        return st[F_CREATED] == len(self.items)

    def end_steps(self, st):
        if not self.all_created(st):
            return []
        pa, pb = st[F_PA], st[F_PB]
        if (pa == 'A7' and pb == 'B5') or pa == 'C':
            w = W(st)
            w.set('end')
            self.drain(w)
            return [('end', w.freeze())]
        return []

    def start_b(self, w):
        """The commit creates B from the copy of the database: the state S saved at the retirement."""
        b = list(new_instance('B'))
        b[I_ALIVE] = True
        b[I_ONLINE] = True
        b[I_PTS], b[I_QTS], b[I_SEQ], b[I_CHPTS] = w.S
        if 'successor_saves_state' in self.mut and w.B[I_ALIVE]:
            # the second attempt opens the database, in which the failed B saved its state
            b[I_PTS], b[I_QTS], b[I_SEQ], b[I_CHPTS] = w.B[I_PTS], w.B[I_QTS], w.B[I_SEQ], w.B[I_CHPTS]
        # the Client of B is authorized in a later step (RC2), which matters only for a failure of B before it (bfail):
        # without bfail it is authorized at its start, which keeps the number of states; the old designs deliver at once
        b[I_AUTH] = not (self.rc2 and self.bfail)
        b[I_GDDONE] = False
        b[I_SUCC] = True
        b[I_S] = w.S[0]
        # TDLib doesn't save the seq, so the first getDifference of B passes every container up to its answer
        b[I_PASS] = frozenset(x for x in range(w.created) if self.seqt[x] == 's' and self.num[x] <= w.S[2])
        b[I_ID] = 'B' if not w.has('bfail1') else 'B2'
        w.B = b
        w.pb = 'B1'

    def retire(self, w):
        a = w.A
        w.S = (a[I_PTS], a[I_QTS], a[I_SEQ], a[I_CHPTS])
        a[I_RETIRED] = True
        w.set('retired')

    def commit_common(self, w):
        w.set('committed')
        w.A[I_QBUF] = ()  # the Client handles the buffered updates as retired: QTS updates are dropped
        w.A[I_ONLINE] = True
        w.clear('connclosed')
        for k in range(self.nsess):
            if w.sess[k][S_OWNER] == 'A' and not w.sess[k][S_CONN]:
                self.scell(w, k, 'net_on', 'to_A_CONN')
                self.connect(w, k, 'A', w.sess[k][S_CONT], None)
        self.start_b(w)

    def close_connections(self, w):
        w.set('connclosed')
        w.A[I_ONLINE] = False
        for k in range(self.nsess):
            if w.sess[k][S_OWNER] == 'A' and w.sess[k][S_CONN]:
                self.scell(w, k, 'net_off', 'to_A_DISC')
                self.disconnect(w, k)

    # ---------------------------------------------------------------- RC2
    def rc2_steps(self, st):
        out = []
        pa, pb, fl = st[F_PA], st[F_PB], st[F_FL]
        a = st[F_A]
        if pa == 'A0':
            out += self.step(st, 'Preparing: HandoverDedup starts', self.rc2_prepare)
        elif pa == 'A1':
            out += self.step(st, 'Pausing: xfirst_main_session, xrelay_updates with markers', self.rc2_pause, False)
            out += self.step(st, 'Pausing with a query in flight on #0', self.rc2_pause, True)
        elif pa == 'A2':
            markers = any(e[0] == MARKER for e in a[I_MBOX])
            if 'clean' not in fl and (not markers or 'markers_ignored' in self.mut) and self.holds_nothing(a) and (
                    not a[I_GD] or 'clean_ignores_getdifference' in self.var):
                out += self.step(st, 'the clean point (answer to xrelay_updates)', self.rc2_clean)
            if self.toolong and not a[I_FORCED] and not a[I_GD] and 'clean' not in fl:
                # updatesTooLong from the server (or another reason of TDLib): A runs getDifference with nothing held
                out += self.step(st, 'A gets updatesTooLong', self.a_too_long)
            if 'q0' in fl and st[F_SESS][0][S_OWNER] == 'A' and st[F_SESS][0][S_CONN]:
                out += self.step(st, '#0 becomes idle (xfirst_main_session_idle)', self.rc2_idle0)
            if ('clean' in fl or 'no_clean' in self.mut) and 'q0' not in fl:
                out += self.step(st, 'Cut: requests delayed, setNetworkType(none)', self.rc2_cut)
        elif pa == 'A3':
            if 'connclosed' not in fl:
                out += self.step(st, 'A closes its connections (network off)', self.close_connections)
            if 'retired' not in fl:
                out += self.step(st, 'network-off answered: retire, the state S is saved', self.rc2_retire)
            elif 'released' not in fl and 'orphan0' not in self.mut:
                out += self.step(st, 'xrelease_first_main_session answered: the record of #0 is published',
                                 self.rc2_release)
            if 'retired' in fl and ('released' in fl or 'orphan0' in self.mut or 'release_not_awaited' in self.mut):
                out += self.step(st, 'the copy is ready: commit', self.rc2_commit)
        elif pa == 'A4':
            if pb not in ('B0', 'B1') and st[F_B][I_AUTH]:
                # connectionStateReady reaches the Client of B only after its authorization
                out += self.step(st, 'requests go to B (wait_connected)', self.rc2_route)
            if self.lifetime:
                out += self.step(st, 'lifetime of A expired', self.rc2_lifetime)
        elif pa == 'A5':
            # K5: the gate waits until A holds nothing, as the clean point: what A holds from the result of its own
            # request is not copied to B
            relaxed = 'clean_ignores_getdifference' in self.var
            if 'gate_ignores_held' in self.mut or (self.holds_nothing(a) and (relaxed or (not a[I_GD] and
                                                                                       not a[I_FORCED]))):
                out += self.step(st, 'can_close_for_restart and A holds nothing: td_api::close with the network on',
                                 self.rc2_gate)
            if self.lifetime:
                out += self.step(st, 'lifetime of A expired', self.rc2_lifetime)
        elif pa == 'A6':
            if a[I_CLOSED] and 'sessclosed' not in fl:
                out += self.step(st, 'A closes its sessions and hands them over', self.rc2_close_sessions)
                if self.can_replace(st):
                    for k in range(1, self.nsess):
                        if st[F_SESS][k][S_OWNER] == 'A' and not st[F_SESS][k][S_PEND]:
                            out += self.step(st, 'A closes its sessions and hands them over except S%d, which failed' % k,
                                             self.rc2_close_sessions, k)
            if 'sessclosed' in fl:
                out += self.step(st, 'Td of A is closed', self.rc2_closed)
        if pa in ('A1', 'A2', 'A3') and 'committed' not in fl:
            out += self.step(st, 'cancel (or a deadline)', self.rc2_cancel)
        if 'release_not_awaited' in self.mut and pa == 'A4' and 'released' not in fl:
            out += self.step(st, 'xrelease_first_main_session answered late', self.rc2_release)
        # B
        if pb == 'B1':
            out += self.rc2_b_ready(st)
        if self.replaced and pb in ('B2', 'B3', 'B4', 'B5'):
            for k in range(self.nsess):
                if ('replace', k) in fl and (k == 0 or 'resized' in fl):
                    out += self.step(st, 'B creates S%d with a new session_id' % k, self.rc2_b_create_anew, k)
        if st[F_RELAY][5] >= 0:
            out += self.step(st, 'B becomes the consumer of the relay', self.b_assign)
        if (pb in ('B2', 'B3') and pa == 'A7' and 'resized' not in fl) or (pb == 'B4' and self.to_continue(st)):
            out += self.rc2_b_resize(st)
        if (pb == 'B4' and not st[F_B][I_FORCED] and not st[F_B][I_GD] and st[F_B][I_GDDONE] and st[F_B][I_AUTH] and
                not self.to_continue(st)):
            relay = st[F_RELAY]
            read_all = relay[5] < 0 and ((len(relay[2]) == len(relay[1])) if isinstance(relay[2], frozenset) else (
                relay[2] == len(relay[1])))
            if read_all:
                out += self.step(st, 'B is normal: the relay is read and erased', self.rc2_b_normal)
        if pb in ('B2', 'B3', 'B4') and not st[F_B][I_AUTH]:
            out += self.step(st, 'the Client of B is authorized (xsuccessor_authorized)', self.rc2_b_authorized)
        # ClientManager::hangup_shared: a second attempt only for a B, whose Client wasn't authorized, while A is alive;
        # after the close of A the bot is removed (an emergency, as after a second failure)
        if self.bfail and pb in ('B1', 'B2', 'B3') and pa in ('A4', 'A5', 'A6', 'A7') and not st[F_B][I_AUTH]:
            out += self.step(st, 'B fails', self.rc2_b_fail)
        if 'record_ttl_expires' in self.mut:
            for k in range(self.nsess):
                if st[F_SESS][k][S_OWNER] == 'T':
                    out += self.step(st, 'the record of %s expires' % self.names[k], self.expire_record, k)
        out += self.end_steps(st)
        return out

    def rc2_prepare(self, w):
        self.cell(w, 'A', w.pa, 'prepare', 'to_A1')
        w.pa = 'A1'
        if 'guard_from_commit' not in self.mut:
            w.guard[0] = True
            w.guard[1] = frozenset()

    def rc2_pause(self, w, q0):
        w.pa = 'A2'
        if q0:
            w.set('q0')
        if 'no_relay' not in self.mut:
            w.relay[0] = True
            self.open_scope(w, 'A')
            # every live session of the main DC sends a marker after the packet it is parsing: through the same path
            w.A[I_MBOX] = w.A[I_MBOX] + ((MARKER, ''),)
        if 'no_clean' in self.mut:
            w.set('clean')

    def rc2_clean(self, w):
        self.cell(w, 'A', w.pa, 'E6', 'latch')
        w.set('clean')

    def a_too_long(self, w):
        w.A[I_FORCED] = True

    def rc2_idle0(self, w):
        self.cell(w, 'A', w.pa, 'E7', 'count')
        w.clear('q0')

    def rc2_cut(self, w):
        w.pa = 'A3'

    def rc2_retire(self, w):
        self.cell(w, 'A', w.pa, 'E8', 'retire')
        self.retire(w)

    def rc2_release(self, w):
        self.cell(w, 'A', w.pa, 'E9', 'save_and_copy')
        self.scell(w, 0, 'release0', 'to_HANDED')
        self.hand_over(w, 0)
        w.set('released')

    def rc2_commit(self, w):
        self.cell(w, 'A', w.pa, 'E10', 'to_A4')
        w.pa = 'A4'
        if 'guard_from_commit' in self.mut:
            w.guard[0] = True
        self.commit_common(w)

    def rc2_route(self, w):
        self.cell(w, 'A', w.pa, 'E12', 'to_A5')
        w.pa = 'A5'

    def rc2_gate(self, w):
        self.cell(w, 'A', w.pa, 'E13', 'to_A6')
        self.to_a6(w)

    def rc2_lifetime(self, w):
        self.cell(w, 'A', w.pa, 'E17', 'emergency_to_A6')
        self.to_a6(w)

    def to_a6(self, w):
        w.pa = 'A6'
        w.A[I_MBOX] = w.A[I_MBOX] + ((CLOSE, ''),)

    def can_replace(self, st):
        return self.replaced and 'replaced' not in st[F_FL]

    def lose_session(self, w, k):
        """The session k of A, in which the server keeps nothing, isn't continued: B creates a new one later."""
        w.sess[k] = [None, False, (), () if self.track else False, False, True]
        w.set('replaced')
        w.set(('replace', k))

    def rc2_b_create_anew(self, w, k):
        w.clear(('replace', k))
        self.connect(w, k, 'B', False, None)
        if 'i6_new_session_ignored' not in self.mut:
            self.open_scope(w, 'B')
        w.B[I_FORCED] = True  # updatesTooLong of new_session_created, as in vanilla TDLib

    def rc2_close_sessions(self, w, failed=None):
        w.set('sessclosed')
        if failed is not None:
            self.lose_session(w, failed)
        for k in range(self.nsess):
            if w.sess[k][S_OWNER] == 'A':
                self.scell(w, k, 'close_A', 'to_HANDED')
                self.hand_over(w, k)

    def rc2_closed(self, w):
        self.cell(w, 'A', w.pa, 'E14', 'to_A7')
        w.pa = 'A7'
        w.A[I_ALIVE] = False
        w.A[I_ONLINE] = False
        if 'journal_erased_at_close' in self.mut and not w.relay[3]:
            # UpdateRelay::remove_instance of stage 4: no producer and no consumer left
            w.relay[1] = ()
            w.relay[2] = frozenset() if 'relay_not_fifo' in self.mut else 0
        # HandoverDedup::on_old_instance_closed: the overlap ends, the entries of other instances are erased
        w.guard[0] = False
        w.guard[1] = frozenset(e for e in w.guard[1] if e[1] == 'A')

    def rc2_cancel(self, w):
        self.cell(w, 'A', w.pa, 'E15', 'to_C')
        w.pa = 'C'
        w.relay[0] = False
        w.relay[1] = ()
        w.guard[0] = False
        w.guard[1] = frozenset()
        w.clear('q0')
        w.A[I_ONLINE] = True
        if w.A[I_RETIRED]:
            w.A[I_RETIRED] = False
            for x in w.A[I_QBUF]:
                self.count(w, x)
            w.A[I_QBUF] = ()
        if w.has('released') and 'cancel_without_reset' not in self.mut:
            self.scell(w, 0, 'return0', 'to_A_CONN')
            self.connect(w, 0, 'A', True, None)
            self.open_scope(w, 'A')
            w.clear('released')
        for k in range(self.nsess):
            if w.sess[k][S_OWNER] == 'A' and not w.sess[k][S_CONN]:
                self.scell(w, k, 'net_on', 'to_A_CONN')
                self.connect(w, k, 'A', w.sess[k][S_CONT], None)

    def rc2_b_ready(self, st):
        out = []
        s0 = st[F_SESS][0]
        if s0[S_OWNER] == 'T':
            w0 = W(st)
            for split in self.splits(w0, 0):
                w = W(st)
                self.b_subscribe(w)
                w.pb = 'B2'
                self.scell(w, 0, 'continue_B', 'to_B_CONN')
                self.connect(w, 0, 'B', True, split)
                self.open_scope(w, 'B')
                out.append(('B ready: subscribes to the relay, continues #0 (prefix %s acknowledged)' % split,
                            w.freeze()))
            if self.can_replace(st) and not s0[S_PEND]:
                w = W(st)
                self.b_subscribe(w)
                w.pb = 'B2'
                self.open_scope(w, 'B')
                self.lose_session(w, 0)
                out.append(('B ready: subscribes to the relay, continues #0, which the server refuses', w.freeze()))
        else:
            # no record: a new #0 with a new session_id (mutations orphan0, release_not_awaited, record_ttl_expires)
            w = W(st)
            self.b_subscribe(w)
            w.pb = 'B2'
            self.connect(w, self.sb, 'B', False, None)
            out.append(('B ready: subscribes to the relay, creates a new #0', w.freeze()))
        return out

    def b_subscribe(self, w):
        self.cell(w, 'A', w.pa, 'E11', 'none')
        w.relay[3] = True
        if 'subscribe_not_atomic' in self.mut:
            w.relay[5] = len(w.relay[1])  # the journal is taken; B becomes the consumer in a later step

    def b_assign(self, w):
        # the copies published after the journal was taken are neither in it nor sent to B
        w.relay[4] = w.relay[4] | frozenset(range(w.relay[5], len(w.relay[1])))
        w.relay[5] = -1

    def to_continue(self, st):
        """The sessions #1.., which B still continues after its resize, in their order."""
        if 'resized' not in st[F_FL]:
            return []
        return [k for k in range(1, self.nsess) if st[F_SESS][k][S_OWNER] == 'T']

    def rc2_b_resize(self, st):
        """B grows after the close of A: its SessionMultiProxy creates the Sessions #1.. in their order, and each one
        continues its session in a step of its own (Session::continue_session, Td::on_continued_session), so that the
        getDifference forced by the first one can be requested and answered between them; the first step is the
        resize."""
        out = []
        first = 'resized' not in st[F_FL]
        ks = [k for k in range(1, self.nsess) if st[F_SESS][k][S_OWNER] == 'T'][:1]
        w0 = W(st)
        for splits in product(*[self.splits(w0, k) for k in ks]):
            w = W(st)
            if first:
                self.cell(w, 'B', w.pb, 'predecessor_closed', 'to_B4')
                w.pb = 'B4'
            for k, split in zip(ks, splits):
                self.scell(w, k, 'continue_B', 'to_B_CONN')
                self.connect(w, k, 'B', True, split)
            if ks:
                self.open_scope(w, 'B')
            if first:
                if 'orphan0' in self.mut and w.sess[0][S_OWNER] == 'T':
                    self.scell(w, 0, 'orphaned', 'to_ORPHAN')
                    w.sess[0][S_OWNER] = 'X'
                w.set('resized')
            if ks or not self.replaced:
                # updatesTooLong of every session of the closed A, which B continues; B ignores it, while a getDifference
                # runs (0008)
                self.rc2_force(w, 'B')
            out.append(('%s %s (prefix %s acknowledged)' % (
                'B resizes: continues' if first else 'B continues', ','.join(self.names[k] for k in ks) or 'nothing',
                splits[0] if splits else None), w.freeze()))
        if ks and self.can_replace(st) and not st[F_SESS][ks[0]][S_PEND]:
            w = W(st)
            if first:
                self.cell(w, 'B', w.pb, 'predecessor_closed', 'to_B4')
                w.pb = 'B4'
                w.set('resized')
            self.open_scope(w, 'B')
            self.rc2_force(w, 'B')
            self.lose_session(w, ks[0])
            out.append(('%s S%d, which the server refuses' % ('B resizes: continues' if first else 'B continues', ks[0]),
                        w.freeze()))
        return out

    def rc2_b_normal(self, w):
        w.pb = 'B5'

    def rc2_b_authorized(self, w):
        self.cell(w, 'B', w.pb, 'authorized', 'deliver_kept')
        self.authorize(w, 'B')

    def rc2_b_fail(self, w):
        self.cell(w, 'B', w.pb, 'b_fail', 'emergency')
        if w.has('bfail1') or w.pa == 'A7':
            self.cell(w, 'A', w.pa, 'E16', 'emergency')
            w.set('emergency')
            return
        w.set('bfail1')
        # B closes: its continued #0 goes back to the table (close_flag), the relay is kept for the second attempt
        for k in range(len(w.sess)):
            if w.sess[k][S_OWNER] == 'B':
                if k == self.sb:
                    w.sess[k][S_OWNER] = 'X'
                    w.sess[k][S_CONN] = False
                else:
                    self.hand_over(w, k, 'bfail_unseeded' not in self.var)
        w.relay[2] = frozenset() if 'relay_not_fifo' in self.mut else 0
        w.relay[3] = False
        w.relay[4] = frozenset()
        w.relay[5] = -1
        self.start_b(w)

    def expire_record(self, w, k):
        self.scell(w, k, 'expire', 'to_ORPHAN')
        w.sess[k][S_OWNER] = 'X'

    # ---------------------------------------------------------------- v10.3.5
    def old_steps(self, st):
        out = []
        pa, pb, fl = st[F_PA], st[F_PB], st[F_FL]
        a = st[F_A]
        quiet = self.design == 'old' or not a[I_MBOX]
        if pa == 'A0':
            out += self.step(st, 'Cut: setNetworkType(none)', self.old_cut)
        elif pa == 'A3':
            if 'connclosed' not in fl:
                out += self.step(st, 'A closes its connections (network off)', self.close_connections)
            if 'retired' not in fl and quiet:
                out += self.step(st, 'quiet: retire, the state S is saved', self.retire)
            if 'retired' in fl:
                out += self.step(st, 'the copy is ready: commit', self.old_commit)
        elif pa == 'A4':
            if pb not in ('B0', 'B1'):
                out += self.step(st, 'requests go to B', self.old_route)
        elif pa == 'A5':
            out += self.step(st, 'A disables its network (Disable network of retired)', self.old_a_off)
        elif pa == 'A5off':
            if quiet:
                out += self.step(st, 'quiet: td_api::close offline', self.old_close)
        if pb == 'B1':
            w = W(st)
            self.connect(w, self.sb, 'B', False, None)
            w.pb = 'B2'
            out.append(('B ready: a new #0 of its own', w.freeze()))
        if pb in ('B2', 'B3') and pa == 'A7' and 'resized' not in fl:
            ks = [k for k in range(1, self.nsess) if st[F_SESS][k][S_OWNER] == 'T']
            w0 = W(st)
            for splits in product(*[self.splits(w0, k) for k in ks]):
                w = W(st)
                for k, split in zip(ks, splits):
                    self.connect(w, k, 'B', True, split)
                w.B[I_FORCED] = True
                w.pb = 'B4'
                w.set('resized')
                out.append(('B resizes: continues #1.. (prefixes %s acknowledged)' % (splits,), w.freeze()))
        if pb == 'B4' and not st[F_B][I_FORCED] and not st[F_B][I_GD] and st[F_B][I_GDDONE]:
            out += self.step(st, 'B is normal', self.rc2_b_normal)
        out += self.end_steps(st)
        return out

    def old_cut(self, w):
        w.pa = 'A3'

    def old_commit(self, w):
        w.pa = 'A4'
        w.guard[0] = True  # HandoverDedup::start at the commit
        self.commit_common(w)

    def old_route(self, w):
        w.pa = 'A5'

    def old_a_off(self, w):
        w.pa = 'A5off'
        w.A[I_ONLINE] = False
        for k in range(self.nsess):
            if w.sess[k][S_OWNER] == 'A' and w.sess[k][S_CONN]:
                self.disconnect(w, k)

    def old_close(self, w):
        w.pa = 'A7'
        a = w.A
        a[I_ALIVE] = False
        a[I_MBOX] = ()
        for k in range(self.nsess):
            if w.sess[k][S_OWNER] == 'A':
                if k == 0:
                    # Session::hand_over_session: B has a live #0 of its own, so #0 of A is never continued
                    w.sess[k][S_OWNER] = 'X'
                    w.sess[k][S_CONN] = False
                else:
                    self.hand_over(w, k)
        w.guard[0] = False
        w.guard[1] = frozenset(e for e in w.guard[1] if e[1] == 'A')

    # ---------------------------------------------------------------- the end
    def drain(self, w):
        """Completes the work of the final state in one fixed order; getDifference omits the updates, which are still
        queued in a session or parked (the worst case of T2: they are delivered by the session, if ever)."""
        while True:
            progress = False
            for k in range(len(w.sess)):
                while w.sess[k][S_CONN] and w.sess[k][S_PEND]:
                    self.deliver(w, k)
                    progress = True
            while w.A[I_ALIVE] and not w.A[I_CLOSED] and w.A[I_MBOX]:
                self.a_dequeue(w)
                progress = True
            relay = w.relay
            if w.B[I_ALIVE] and relay[3]:
                if isinstance(relay[2], frozenset):
                    for idx in range(len(relay[1])):
                        if idx not in w.relay[2]:
                            w.relay[2] = w.relay[2] | {idx}
                            x, prod = relay[1][idx]
                            if prod != w.B[I_ID]:
                                self.receive(w, 'B', x, 'relay')
                            progress = True
                else:
                    while w.relay[2] < len(w.relay[1]):
                        x, prod = w.relay[1][w.relay[2]]
                        w.relay[2] += 1
                        if w.relay[2] - 1 not in w.relay[4] and prod != w.B[I_ID]:
                            self.receive(w, 'B', x, 'relay')
                        progress = True
            parked = set()
            for s in w.sess:
                parked |= set(s[S_PEND])
                if isinstance(s[S_UNA], tuple) and (self.unseeded or not s[S_SEED]):
                    parked |= set(s[S_UNA])
            for who in ('A', 'B'):
                i = w.inst(who)
                if i[I_ALIVE] and i[I_ONLINE] and not i[I_CLOSED] and (self.needs_gd(i) or i[I_GD]):
                    if not i[I_GD]:
                        i[I_OSLARM] = i[I_OSLNEED]  # requested now, after every continuation
                        self.gd_requested(w, who)
                    self.difference(w, who, parked, i[I_GDSTART] if i[I_GD] else i[I_PTS])
                    progress = True
                if i[I_ALIVE] and i[I_ONLINE] and not i[I_CLOSED] and i[I_CHHELD]:
                    self.channel_difference(w, who, parked)
                    progress = True
            if not progress:
                return

    @staticmethod
    def progress(key):
        """The progress of a packed state: no step decreases it (run() asserts that on every step), so that the explorer
        may forget the states of a smaller progress, which it handled: no step can reach them again. In this order: a
        failure of B (which starts B again), the phases of A and B, the created items, the length of the journal of the
        relay and the read copies."""
        pa, pb, created, fl, _, _ = _PARTS[key >> P_REST]
        journal, read = _PARTS[(key >> P_RELAY) & PART_MASK][1:3]
        return ('bfail1' in fl, PHASES_A.index(pa), pb, created, len(journal),
                read if isinstance(read, int) else len(read))

    def run(self, max_examples=1, limit=None, paths=False):
        """Explores every reachable state; returns the counts and the final states, which violate the oracle, with an
        example interleaving of each, if paths is set (a path costs memory). The states are handled in the order of
        their progress: found maps every progress, which isn't finished, to its found packed states and their paths, and
        a finished progress is forgotten."""
        _PARTS.clear()
        _INDEX.clear()
        self.visited.clear()
        first = W(self.initial()).freeze()
        found = {self.progress(first): {first: None}}
        progress_of = {}  # the parts, which decide the progress -> the progress
        fields = PART_MASK << P_REST | PART_MASK << P_RELAY
        res = dict(states=0, terminals=0, emergency=0, deadlocks=[], lost={}, dup={}, residue={}, rollback=[],
                   rollback_cross=[],
                   guard_removed=0, max_count={})
        while found:
            current = min(found)
            states = found[current]
            stack = list(states)
            while stack:
                key = stack.pop()
                st = unpack(key)
                path = states[key]
                res['states'] += 1
                if limit is not None and res['states'] > limit:
                    res['limit'] = True
                    return res
                succ = self.successors(st)
                if not succ:
                    fl = st[F_FL]
                    if 'emergency' in fl:
                        res['emergency'] += 1
                        continue
                    if 'end' not in fl:
                        if len(res['deadlocks']) < max_examples:
                            res['deadlocks'].append(self.path(path))
                        continue
                    res['terminals'] += 1
                    self.judge(st, path, res, max_examples)
                    continue
                for label, n in succ:
                    progress = progress_of.get(n & fields)
                    if progress is None:
                        progress = progress_of[n & fields] = self.progress(n)
                    if progress == current:
                        if n not in states:
                            states[n] = (label, path) if paths else None
                            stack.append(n)
                        continue
                    assert progress > current, (current, label, progress)
                    states_of = found.setdefault(progress, {})
                    if n not in states_of:
                        states_of[n] = (label, path) if paths else None
            del found[current]
        return res

    def loss_cause(self, st, x):
        """'@rc2' or '@gap' for a lost item, which an instance dropped as old, if the losses are attributed."""
        if self.attribute:
            for cause in ('rc2', 'gap'):
                if ('dropped', x, cause) in st[F_FL]:
                    return '@' + cause
        return ''

    @staticmethod
    def path(link):
        out = []
        while link is not None:
            out.append(link[0])
            link = link[1]
        return list(reversed(out))

    def judge(self, st, path, res, max_examples):
        counts, _, rollback, _, rollback_cross = st[F_BOT]
        dual = dict(st[F_DUAL])
        lost = tuple(self.items[x] + self.loss_cause(st, x) for x in range(len(self.items)) if counts[x] == 0)
        if lost:
            ex = res['lost'].setdefault(lost, [0, []])
            ex[0] += 1
            if len(ex[1]) < max_examples:
                ex[1].append(self.path(path))
        dups = tuple(self.items[x] for x in range(len(self.items)) if counts[x] > 1 and x not in dual)
        if dups:
            ex = res['dup'].setdefault(dups, [0, []])
            ex[0] += 1
            if len(ex[1]) < max_examples:
                ex[1].append(self.path(path))
        for x, cls in dual.items():
            key = (self.items[x], cls, counts[x])
            ex = res['residue'].setdefault(key, [0, []])
            ex[0] += 1
            if counts[x] > 1 and len(ex[1]) < max_examples:
                ex[1].append(self.path(path))
        if rollback:
            res['rollbacks'] = res.get('rollbacks', 0) + 1
            if len(res['rollback']) < max_examples:
                res['rollback'].append(self.path(path))
        if rollback_cross:
            res['rollbacks_cross'] = res.get('rollbacks_cross', 0) + 1
            if len(res['rollback_cross']) < max_examples:
                res['rollback_cross'].append(self.path(path))
        for x in range(len(self.items)):
            res['max_count'][self.items[x]] = max(res['max_count'].get(self.items[x], 0), counts[x])


# ---------------------------------------------------------------------- the state x event matrix of RC2 (report, 6.4)
# A cell is (machine, state, event): its value is (required effects, allowed effects); a cell, which is not listed, is
# impossible (the code of RC2 must assert it with a CHECK or a log line). A required effect must be visited by the
# configurations, which check the matrix; an allowed effect may be visited; any other visit is a violation. Codes of
# effects: o handled by A, o+k handled by A and copied, k only copied, count a fact counted, to_X a transition,
# emergency a logged emergency transition, none no effect. The refinements of 6.4, which the model shows, are marked
# with REFINED and explained in test/handover/model/README.md.
def _cells():
    c = {}

    def put(machine, states, event, required=(), allowed=()):
        for state in states.split():
            c[(machine, state, event)] = (frozenset(required), frozenset(allowed) | frozenset(required))

    a_live = 'A0 A1 A2 A3 A4 A5 A6'
    put('A', 'A0', 'prepare', ['to_A1'])
    put('A', 'A0 A1 C', 'E1', ['o'])
    put('A', 'A2 A3 A4 A5', 'E1', ['o+k'])
    put('A', 'A6', 'E1', ['k'])  # REFINED: td_api::close is queued behind the parsed pushes, so 'o+k' can't follow
    put('A', 'A0 A1 C', 'E2', ['o'])
    put('A', 'A2 A3', 'E2', ['o+k'])
    put('A', a_live + ' C', 'E3', ['o'])
    put('A', 'A0 A1 A2 A3 A4 A5 C', 'E4', ['o'])
    put('A', 'A6', 'E4', ['drop'], ['o'])  # REFINED: before the close flag of Td the answer is applied
    put('A', 'A2', 'E5', ['count'])
    put('A', 'C', 'E5', [], ['none'])
    put('A', 'A2', 'E6', ['latch'])
    put('A', 'A2', 'E7', ['count'])
    put('A', 'A3', 'E8', ['retire'])
    put('A', 'A3', 'E9', ['save_and_copy'])
    put('A', 'A3', 'E10', ['to_A4'])
    put('A', 'A4', 'E11', ['none'])
    put('A', 'A5 A6 A7', 'E11', [], ['none'])  # after the lifetime or a failure of B
    put('A', 'A4', 'E12', ['to_A5'])
    put('A', 'A5', 'E13', ['to_A6'])
    put('A', 'A6', 'E14', ['to_A7'])
    put('A', 'A1 A2 A3', 'E15', ['to_C'])
    put('A', 'A4', 'E16', ['emergency'])
    # a B, whose Client isn't authorized, gets no requests (A5 needs them); A6 after the lifetime, A7 after the close
    put('A', 'A6 A7', 'E16', [], ['emergency'])
    put('A', 'A4 A5', 'E17', ['emergency_to_A6'])

    put('B', 'B0 B1', 'relay_publish', ['buffer'])
    put('B', 'B2 B3', 'relay_publish', ['direct'], ['buffer'])  # buffer: subscribe_not_atomic only
    put('B', 'B2 B3 B4', 'relay', ['process'])
    put('B', 'B2 B3 B4 B5', 'push0', ['process'])
    put('B', 'B4 B5', 'pushk', ['process'])
    put('B', 'B2', 'repeat0', ['seen_drop'])
    put('B', 'B4', 'repeatk', ['seen_drop'])
    put('B', 'B2 B3 B4', 'skip_le_S', ['I5'])
    put('B', 'B5', 'skip_le_S', [], ['I5'])
    put('B', 'B2 B3 B4', 'old_seq', ['process'], ['drop'])  # drop: I6 ended by a container in sequence
    put('B', 'B5', 'old_seq', [], ['process', 'drop'])  # REFINED: I6 stays for continued sessions until their backlog
    put('B', 'B2 B3 B4', 'authorized', ['deliver_kept'])
    put('B', 'B3', 'predecessor_closed', ['to_B4'])
    put('B', 'B2', 'predecessor_closed', [], ['to_B4'])  # REFINED: A's gate waits for routing, not for B's getDifference
    put('B', 'B1 B2 B3', 'b_fail', ['emergency'])
    put('B', 'B2 B3 B4', 'own_publish', ['copy'])  # K2: the successor copies its pushes until it is normal

    for m in ('sigma0', 'sigmak'):
        put(m, 'A_CONN', 'push', ['to_A'])
        put(m, 'A_DISC HANDED', 'push', ['park'])
        put(m, 'B_CONN', 'push', ['to_B'])
        put(m, 'A_CONN', 'net_off', ['to_A_DISC'])
        put(m, 'HANDED', 'continue_B', ['to_B_CONN'])
    put('sigmak', 'A_DISC', 'net_on', ['to_A_CONN'])
    put('sigma0', 'A_DISC', 'net_on', [], ['to_A_CONN'])  # by a cancel after the connections closed
    put('sigma0', 'A_DISC', 'release0', ['to_HANDED'])
    put('sigma0', 'A_CONN', 'release0', [], ['to_HANDED'])  # REFINED: the release closes #0 itself
    put('sigmak', 'A_CONN', 'close_A', ['to_HANDED'])
    put('sigma0', 'HANDED', 'return0', ['to_A_CONN'])
    return c


EXPECTED_CELLS = _cells()


def check_cells(cov, need_required=True):
    """Returns the violations (visited impossible cells or effects) and the missing required effects."""
    violations, missing = [], []
    for key, effects in sorted(cov.items()):
        exp = EXPECTED_CELLS.get(key)
        if exp is None:
            violations.append('%s/%s/%s: impossible, visited with %s' % (key + (','.join(sorted(effects)),)))
            continue
        extra = effects - exp[1]
        if extra:
            violations.append('%s/%s/%s: unexpected effects %s' % (key + (','.join(sorted(extra)),)))
    if need_required:
        for key, (required, _) in sorted(EXPECTED_CELLS.items()):
            lack = required - cov.get(key, frozenset())
            if lack:
                missing.append('%s/%s/%s: never %s' % (key + (','.join(sorted(lack)),)))
    return violations, missing


def describe(res):
    lines = []
    lines.append('states %d, final states %d, emergency finals %d, deadlocks %d%s' % (
        res['states'], res['terminals'], res['emergency'], len(res['deadlocks']),
        ', STATE LIMIT REACHED' if res.get('limit') else ''))
    lines.append('losses: ' + (', '.join('%s in %d finals' % ('+'.join(k), v[0]) for k, v in sorted(res['lost'].items()))
                               or 'none'))
    lines.append('duplicates: ' + (', '.join('%s in %d finals' % ('+'.join(k), v[0])
                                             for k, v in sorted(res['dup'].items())) or 'none'))
    if res['residue']:
        lines.append('dual routing (R4): ' + ', '.join('%s %s delivered %d times in %d finals' % (k[0], k[1], k[2], v[0])
                                                       for k, v in sorted(res['residue'].items())))
    lines.append('rollbacks of an edit: by one instance in %d finals, across the instances in %d finals' % (
        res.get('rollbacks', 0), res.get('rollbacks_cross', 0)))
    return lines


if __name__ == '__main__':
    import argparse
    p = argparse.ArgumentParser(description='Run one configuration of the model and print its result.')
    p.add_argument('items')
    p.add_argument('--design', default='rc2', choices=DESIGNS)
    p.add_argument('--mutation', action='append', default=[])
    p.add_argument('--variant', action='append', default=[])
    p.add_argument('--nonatomic', action='store_true')
    p.add_argument('--sessions', type=int, default=2)
    p.add_argument('--duprouting', action='store_true')
    p.add_argument('--bfail', action='store_true')
    p.add_argument('--toolong', action='store_true')
    p.add_argument('--nolifetime', action='store_true')
    p.add_argument('--attribute', action='store_true', help='report a dropped lost item as <item>@rc2 or <item>@gap')
    p.add_argument('--replaced', action='store_true', help='B can not continue one session of A and opens a new one')
    p.add_argument('--examples', action='store_true')
    args = p.parse_args()
    model = Model(args.items.split(','), args.design, args.mutation, args.variant, not args.nonatomic, args.sessions,
                  args.duprouting, args.bfail, args.toolong, not args.nolifetime, args.attribute, args.replaced)
    r = model.run(paths=args.examples)
    for line in describe(r):
        print(line)
    if args.examples:
        for kind in ('lost', 'dup', 'residue'):
            for k, v in sorted(r[kind].items()):
                for ex in v[1]:
                    print('%s %s: %s' % (kind, k, ' | '.join(ex)))
        for name in ('rollback', 'rollback_cross', 'deadlocks'):
            for ex in r[name]:
                print('%s: %s' % (name, ' | '.join(ex)))

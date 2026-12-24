# The exhaustive model of the switch of a hot handover

`handover_model.py` explores every order of the events of the switch of a hot handover, with no time at all, and
checks each final state with the oracle "every update created by the server reaches getUpdates exactly once".
`model_check.py` runs the configurations below, asserts the criteria and exits with a non-zero code on a failure. It
needs Python 3 and its standard library only.

```
python3 test/handover/model/model_check.py            # the bounded configurations, about 15 minutes; in test/run_all.sh
python3 test/handover/model/model_check.py --full --results full.jsonl   # also three updates and three sessions of A;
                                                      # hours; run it again to continue after an interruption
python3 test/handover/model/model_check.py --examples # with an interleaving of each finding
python3 test/handover/model/model_check.py --keys     # only the temporary keys (key_model.py), about 20 seconds
python3 test/handover/model/key_model.py 'a cancel' v10_3_6 --examples   # one set of the keys with a mutation
python3 test/handover/model/handover_model.py m1,u1 --nonatomic --mutation no_seed --examples   # one configuration
python3 test/handover/model/handover_model.py m1,m2,cs1 --nonatomic --attribute   # a lost item as <item>@gap or @rc2
```

The model proves the logic of a scheme, not its implementation: the TDLib components, the wire tests with the fake
DC and the end-to-end tests check the code.

## What is modeled

**Designs.**

| Design | Meaning |
|---|---|
| `old` | v10.3.5: the cut and the close of A after a quiet wait, which is time and therefore modeled as "at any moment"; B has a new `#0` of its own; A is closed offline with `#0` orphaned and `#1..` continued without seeded duplicate checkers; the 0005 rules "before the first getDifference" and "PTS up to the start of getDifference", known = loaded or delivered; HandoverDedup from the commit |
| `old_events` | v10.3.5 with every timer replaced by its ideal fact: the cut and the close wait until the mailbox of A is empty |
| `rc2` | "relay and continue" (report, section 4) with the corrections of 4.12 and the decisions of step 3: HandoverDedup from Preparing; the relay and the markers from Pausing (in the server they start in Preparing since the release after v10.3.7, and Pausing begins, when both facts are known; the model has no delivery of queued updates, so its Pausing is the wait and the pause together); the cut after the clean point (markers handled, nothing held, no running getDifference: the strict rule, which the code implements since stage 5; the variant `clean_ignores_getdifference` is the relaxation, which the code used before) and the idle `#0`; network-off, retirement with the saved state S, `#0` released by the fact of its published record, the commit; A closed with the network on after the routing to B, when it holds nothing (the gate, K5); every main session continued exactly once with seeded duplicate checkers; B copies its own pushes to the relay until it is normal (K2; the code stops at the authorization of the Client of B, after which no second attempt comes); in the sets with `bfail` the Client of B keeps every update, until it is authorized, which a failure loses, and B is authorized in a step of its own, before which a failure makes a second attempt, while A is alive (`ClientManager::hangup_shared`), and B' starts from the cut state S (the code doesn't save the state of B before its authorization); I6 by the identity of a container, its seq: in the switch a container with an old seq, which a getDifference passed and the instance never received, is handled once, whatever session it comes from, up to the seq of a getDifference requested after the last event, which opened this scope (the start of the relay, a continuation, a new session of B in place of one, which it doesn't continue), and answered without the relay (the residue of round 3, F4); B continues the sessions `#1..` at its resize one by one, each forcing a getDifference; the always-on queued bit for messages of channels and versions of edits (K4); the identity rule I5 (the S rule only for a cold start, never for the successor) |

**The server** (assumptions R1-R4 and the facts T1, T2 of the report, 4.4 and 1.2): an update is routed at its creation
to one main session of the bot (`--duprouting`: an update without an identifier also to two sessions, R4); a session
without a connection parks it (T1); a session re-sends the unacknowledged messages on its next connection with the same
`msg_id` (R1), and a Session object, or a seeded continuation of it, drops a `msg_id` it received; `getDifference`
returns the PTS updates after the PTS of the caller, but may omit any subset of them (T2), never omits a QTS update
(R2) and answers with the current seq.

**TDLib.** Per instance: PTS, QTS, seq and channel PTS with the updates held in a gap, the updates postponed during a
running `getDifference`, the flag "sent as an update" (I5), the loaded messages (known is not delivered, P7), the
version of an edited message; for A the mailbox Session → Td → UpdatesManager with the relay markers and `td_api::close`,
the retirement (QTS updates after it are dropped by the Client of A, as `is_update_buffering_` and
`get_retired_update_action` do), the close flag. `getDifference` is atomic (as in stage22) or, with `--nonatomic`, a
request and an answer, between which pushes are postponed and the cut, the close or a cancel can happen.

**The guard of the server**, as in the code: `HandoverDedup::is_duplicate` (a copy of the other instance is skipped once,
the entry is erased; `on_old_instance_closed`), the queued bit of the common box (`MessageGapDetector::is_queued`, with
`can_remember = !is_already_queued`), the query ring. The guard is not ideal and is not on from the start: it starts in
Preparing (or at the commit in v10.3.5 and in the mutation `guard_from_commit`), so an update delivered before it is a
checked case.

**Updates and their identity** (report, 6.2).

| Item | Update | Identity and guard |
|---|---|---|
| `m<k>` | a new message of a private chat, PTS; `m2` replies to `m1` | the message; queued bit and HandoverDedup |
| `e<k>` | an edit of the first message, PTS | the message and the edit date; HandoverDedup; no older version after a newer one |
| `c<k>`, `u<k>` | a callback query, an update without an identifier, in a pack with seq 0; `c` targets `m1` | the query ring; the content key of HandoverDedup |
| `cs<k>`, `us<k>` | the same in a container with a seq: an old seq drops it in vanilla TDLib, I6 handles it | as `c`, `u` |
| `q<k>` | a QTS update | no guard: A drops it after the retirement, B gets it by its QTS |
| `ch<k>` | a message of a channel, channel PTS | HandoverDedup and the queued bit (K4) |
| `r<k>` | an update in the result of a request of an instance (for example the poll of `stopPoll`), PTS; no push carries it, so the relay never copies it, and `getDifference` may omit it | the queued bit and HandoverDedup |

**Paths of failure** (report, 4.8): a cancel in Preparing, Pausing and the cut (with `#0` taken back by A), the
lifetime of A (left out with `nolifetime`), with `--replaced` one session of A, which B can't continue, because it failed
at the close of A or the server refuses its continuation (also of `#0`), and which B replaces by a new one, which
continues nothing, at any time after it (nothing is parked in the lost session: that loss is outside of B); a successor failure before the authorization of B and its second attempt
(`bfail`; the second failure, and a failure after the close of A, which removes the bot, are emergency final states,
counted but not judged: the takeover of the copies by A after the second failure is checked by continuation-test R9b
and `continuation_test.py successor_takeover`), a record that expires (`record_ttl_expires`), a late release
(`release_not_awaited`).

**Not modeled**: deleted messages, "too old", unknown users or chats, results of requests with updates, a channel that
loses access (W20), the temporary keys and their renewal (`key_model.py`, above), the counted limit of the relay journal, a failure of B after its authorization (the bot is closed
then), two hops of a push (Session → Td → UpdatesManager are one FIFO mailbox; the hold point H2 of continuation-test
R10 checks the order of the real queue), a mailbox of B (B handles a push when it is delivered), connections
of A, which close one by one at the cut (they close at once), an edit merged into its message by `getDifference`; an
update of a channel, which only `getChannelDifference` returns (every channel item has a push), so that the PTS of a
channel of the cut state, from which B' starts, is checked by continuation-test W30, not by the model (review of round
3, L1); more than one session, which B can't continue, in one switch.

**A race of vanilla TDLib outside of the switch.** If the server puts updates without a sequence into a container with
a seq and `getDifference` doesn't return them, a `getDifference`, which overtakes such a container in the queue of Td,
makes it old and drops them in any TDLib. The sets with `cs`, `us` and no PTS gap have one container with a seq, so
this race of the normal operation can't happen in them; the sets with a PTS gap (`m1,m2,cs1`, `m1,m2,us1`) show it with
the `getDifference`, which fills the gap. In the switch I6 closes it since the residue of round 3; `model_check.py`
judges these sets by the cause of each loss: only a `getDifference` of normal work may lose such an update.

## The oracle

In every final state each item is delivered exactly once. Items routed to two sessions are judged separately as the
residue R4, by the class of the routing (`normal-`/`switch-` and the owners of both sessions, `A`, `B`, `T` a record
in the table). An edit delivered by one instance after a newer version of its message delivered by the same instance is
a rollback; across the instances it is counted separately (K1). A state without successors, which is not final, is a
deadlock. The matrix "state × event" (report, 6.4) is checked over the configurations of RC2: every visited cell and
effect must be expected, every required effect must be visited.

## The matrix: refinements of 6.4

`EXPECTED_CELLS` in `handover_model.py` holds 104 cells of A, B and the sessions σ0 (`#0`) and σk (`#1..`). The `·`
cells of 6.4 for events, which the model doesn't generate in that state, are left out: a visit would be a violation.
The model shows six refinements of 6.4:

1. A6 × push of `#k`: only copied. `td_api::close` is queued in Td behind the pushes parsed before it, so a push parsed
   in A6 is never handled by A.
2. A6 × answer of `getDifference`: applied before the close flag of Td, dropped after it.
3. B5 × container with an old seq: I6 must stay for continued sessions. With the vanilla rule of 6.4 in B5 (variant
   `i6_vanilla_in_normal`) a container in flight when B becomes normal loses its update (`m1,cs1`, `m1,us1`).
4. B2 × `on_predecessor_closed`: possible. The gate of A waits for the routing of requests, not for the first
   `getDifference` of B; the lifetime of A closes it even earlier.
5. σ0 A_CONN × release of `#0`: possible. The answer to network-off comes before the connections close, and the
   release closes `#0` itself.
6. σ0 A_DISC × network on: a cancel after the connections closed.

## The temporary keys: `key_model.py` (2026-12-23)

**What the rounds before missed.** TDLib renews the temporary key of every main session once in 23-24 hours. The release
v10.3.6 lost incoming messages in normal work, because `auth.dropTempAuthKeys` kept the former key of a continued session
after its renewal. No round of the final verification, round 3 included, could show it: `handover_model.py` has sessions,
but no keys, a session of it lives, until its instance is closed, and its final states end with the switch; the scenarios
of `continuation-test` checked, that a key in use is kept (TM15, TM18), but never, that a key out of use is dropped, and
the fake DC kept no session, whose key was replaced, and assigned nothing to it. The renewal wasn't in the list "Not
modeled" either. The rule, which v10.3.6 brought back in the table of the handed over sessions ("until the continuing
Session is closed"), was checked only against an early end of a record, never against a late one.

`key_model.py` explores the keys: the renewal of a key by any Session at any time, the forgotten key (404), the hand over,
the records, the continuation, the options `xkeep_temp_auth_keys`, `xsingle_main_session` and `xprepare_successor_key`,
the watchdog with the queue of its messages and its request in flight (after the reset of `xkeep_temp_auth_keys` the
request is possible at once, as in the code since the review of v10.3.7; W37c checks it), the server, which keeps a key, until a request
without it arrives, and assigns an update to the session of any key, which it keeps; for A, B, the second attempt of B,
the takeover by A after both attempts failed and the normal instance after it. It is a separate model, because an update
and a key meet in one fact only (an update assigned to a session, which nobody reads), and the product of both models
would be too large. The faults are listed at the top of the file. Section 6 of `model_check.py` runs it.

| Set | States | Final states | Result |
|---|---|---|---|
| a handover, one renewal | 1 100 | 5 | no fault |
| the same with an update | 4 533 | 15 | no fault; the window of vanilla TDLib in 5 |
| two renewals | 14 655 | 15 | no fault |
| three sessions | 2 923 | 8 | no fault |
| B has fewer sessions | 2 281 | 7 | no fault |
| B has fewer sessions, with an update | 3 431 | 12 | no fault; the window in 4 |
| B has more sessions | 2 000 | 6 | no fault |
| a cancel, with an update | 6 084 | 27 | no fault; the window in 9 |
| failures of B | 6 261 | 30 | no fault |
| a prepared key (td-patch 0004), a cancel | 11 146 | 26 | no fault |
| a key, which the server forgot | 36 383 | 25 | no fault |
| a failed request | 2 089 | 10 | no fault |
| `--full`: two renewals, with an update | 77 826 | 45 | no fault; the window in 15 |
| `--full`: three sessions, two renewals | 57 821 | 36 | no fault |
| `--full`: failures of B and a cancel, with an update | 30 570 | 128 | no fault; the window in 23 |
| `--full`: failures of B, two renewals | 97 672 | 135 | no fault |
| `--full`: a prepared key, failures of B, a cancel, with an update | 389 029 | 848 | no fault; the window in 85 |

"The window of vanilla TDLib": an update assigned to the former key between the renewal and the first request after it,
which a `getDifference` passed meanwhile, is lost in every TDLib (VERIFICATION.md, "The renewal of the temporary keys").

| Mutation | Killed on | By | Mutation of the code (continuation-test) |
|---|---|---|---|
| `v10_3_6`: the code of v10.3.6 | 12 of 12 sets | `kept`, `lost`, `idle`, `final`, `dropped` | `TM70` |
| `claimed_key_unprotected` | 12 | `dropped` | `TM18` |
| `renewal_not_noticed` | 12 | `kept`, `lost` | `TM71` |
| `unneeded_records_kept` | 2 | `final`, `lost` | `TM72` |
| `successor_record_kept` | 1 | `final` | `TM73` |
| `records_not_awaited` | 11 | `forgotten` | `TM74` |
| `waiting_records_dropped` | 11 | `forgotten` | `TM75` |
| `no_request_in_handover` | 12 | `idle` | `TM76` |
| `other_instance_ignored` | 12 | `dropped` | `TM77` |
| `request_not_postponed` | 3 | `final`, `lost` | `TM78` |
| `unregistered_forgotten` | 1 | `idle` | `TM79` |

The fault `dropped` of `v10_3_6` is a race of the model, not of production: in the model the server can drop a key, as soon
as it exists, before the watchdog gets its registration, while a real key is bound later. The model found one error of
the first version of the fix: a request, which was made for a replaced key, while two instances run, replaced the
postponed one, so a session, which nobody continues, kept its key until the repeated requests of vanilla TDLib
(`request_not_postponed`).

**Not modeled**: the expiration of a key (a key, which only expires, is a fault here), the repeated requests of vanilla
TDLib (6 times in 30 seconds), the binding of a key, two handovers in a row.

## Acceptance 6.8.1 (round 3, 2026-12-22): the complete `--full` on the current model

`model_check.py --full` judged every configuration on the current model (after the residue of round 3): 1 247
configurations, 1 574 812 163 states, `MODEL CHECK PASSED`. The gaps of stage 7 are closed: `no_seed` on its three largest
sets, the 12 mutations, which hadn't run on the sets of `--full`, and the sets added in round 3. The configurations are

- RC2 as specified on the 27 sets of `--full`, the four sets with a replaced session (`REPLACED_SETS`) and the two sets
  with a gap and a container with a seq (`GAP_SEQ_SETS`), each with an atomic and a non-atomic getDifference;
- the three sets with updatesTooLong in the pause, with the strict and the relaxed clean point;
- v10.3.5 and `old_events` on the 18 sets without a failure of B and results of requests, atomic and non-atomic: both
  lose updates on every set;
- the 31 mutations on the 27 sets, those of I6 also on five of the sets added in round 3;
- the eight variants of `VARIANT_RUNS` on the 27 sets, those of I6 also on the five sets.

No configuration was left out, limited or split, and no state is told by a hash: the encoding of a state is exact.

**Memory.** The former explorer needed about 250 bytes for a state, and stage 7 ran out of memory with `no_seed`, whose
three largest sets have 85 808 974, 89 677 498 and 273 535 246 states. The explorer now

- packs a state into one int of seven indexes of its parts (24 bits each; an assertion checks the limit): equal states
  have equal ints and different states have different ones, so there are no collisions;
- handles the states in the order of their progress (a failure of B, the phases of A and B, the created items, the
  length of the journal, the read copies) and forgets the states of a finished progress. No step decreases the progress,
  which `run()` asserts on every step, so no step reaches a forgotten state, and each state is handled and counted once.

`m1,e1,m2` (1 264 631 states) takes 45 MB instead of 320 MB, and the largest configuration took 3.5 GB. The new explorer
gives the same result as the former one in all 766 configurations of the bounded run of the residue of round 3: states,
final and emergency final states, losses, duplicates, rollbacks, deadlocks, the residue of dual routing, visited cells
and violations. An interleaving of a finding is kept only with `--examples`, because the paths cost memory.

**A run of hours.** `--results FILE` appends every finished configuration with the hash of the model and takes the
finished ones of the same model from the file, so a restart loses only the running ones. The run took 18 hours of
processor time, 4.5 hours with 4 to 6 processes at a time; 4 jobs need about 7 GB, if the three largest configurations
meet (an estimate from their own maxima: 3.5, 1.3 and 1.2 GB).

**RC2** (states / final states):

| RC2, set | atomic | non-atomic | Result (final states: atomic / non-atomic) |
|---|---|---|---|
| `m1,c1` | 9 210 / 141 | 17 219 / 229 | exactly once |
| `m1,u1` | 10 022 / 138 | 18 624 / 223 | exactly once |
| `m1,m2` | 18 445 / 265 | 40 637 / 517 | exactly once |
| `m1,e1` | 23 653 / 357 | 50 018 / 666 | rollback across the instances in 39 / 77 (K1) |
| `m1,q1` | 12 211 / 172 | 22 412 / 272 | exactly once |
| `ch1,m1` | 12 142 / 187 | 20 865 / 296 | exactly once |
| `m1,cs1` | 12 413 / 222 | 22 614 / 322 | exactly once |
| `u1,m1`, dual routing | 83 044 / 827 | 180 038 / 1 426 | `u1` delivered up to 3 times (K3) |
| `m1,us1`, dual routing | 82 351 / 1 205 | 194 765 / 2 111 | `us1` delivered up to 2 times (K3) |
| `us1`, dual routing, three sessions of A | 16 790 / 317 | 38 865 / 470 | `us1` delivered up to 2 times (K3) |
| `ch1,ch2,m1` | 155 381 / 1 355 | 280 881 / 2 427 | exactly once |
| `m1,c1`, a failure of B | 42 331 / 276 | 84 129 / 485 | exactly once; 9 395 / 17 461 emergency final states, not judged |
| `m1,q1`, a failure of B | 57 899 / 324 | 111 174 / 559 | exactly once; 13 132 / 23 324 emergency final states, not judged |
| `m1,r1` | 7 528 / 203 | 18 290 / 450 | loss of `r1` in 15 / 76, only through the lifetime of A (K5) |
| `m1,r1`, without the lifetime | 5 978 / 173 | 13 102 / 298 | exactly once |
| `r1,m1` | 3 734 / 117 | 6 934 / 185 | exactly once |
| `m1,m2,c1` | 132 112 / 1 160 | 354 462 / 2 713 | exactly once |
| `m1,m2,m3` | 356 287 / 2 903 | 942 685 / 6 884 | exactly once |
| `m1,m2,c1`, three sessions of A | 471 346 / 2 585 | 1 375 521 / 6 562 | exactly once |
| `m1,e1,c1` | 180 038 / 1 840 | 447 958 / 3 899 | rollback across the instances in 246 / 497 (K1) |
| `m1,e1,m2` | 522 520 / 4 767 | 1 264 631 / 10 126 | rollback across the instances in 880 / 1 745 (K1) |
| `m1,q1,q2` | 123 732 / 1 009 | 322 929 / 2 275 | exactly once |
| `m1,m2,u1`, dual routing | 837 003 / 7 965 | 3 027 196 / 19 787 | `u1` delivered up to 3 times (K3) |
| `m1,m2,c1`, a failure of B | 825 595 / 2 889 | 2 170 373 / 6 880 | exactly once; 195 332 / 456 831 emergency final states, not judged |
| `m1,r1,m2` | 144 921 / 2 042 | 378 865 / 4 730 | loss of `r1` in 97 / 586, only through the lifetime of A (K5) |
| `m1,r1,m2`, without the lifetime | 123 184 / 1 848 | 297 277 / 3 558 | exactly once |
| `m1,e1,m2`, a failure of B | 2 867 637 / 12 136 | 7 014 608 / 25 493 | rollback across the instances in 2 415 / 4 621 (K1); 596 476 / 1 356 242 emergency final states, not judged |
| `cs1`, one replaced session, three sessions of A | 3 731 / 124 | 7 711 / 196 | exactly once |
| `us1`, dual routing, one replaced session, three sessions of A | 40 793 / 886 | 107 692 / 1 728 | `us1` delivered up to 2 times (K3) |
| `m1,cs1`, one replaced session | 31 136 / 695 | 62 933 / 1 075 | exactly once |
| `m1,us1`, dual routing, one replaced session | 168 947 / 3 432 | 418 058 / 5 942 | `us1` delivered up to 2 times (K3) |
| `m1,m2,cs1` | 255 461 / 3 422 | 635 686 / 6 185 | `cs1@gap` in 44 / 67 (the race of vanilla TDLib) |
| `m1,m2,us1`, dual routing | 1 432 049 / 18 702 | 4 600 606 / 37 400 | `us1@gap` in 74 / 101 (the race of vanilla TDLib); `us1` delivered up to 2 times (K3) |

The matrix over these configurations: 103 of the 104 expected cells visited (the other one requires no effect), no
impossible cell or effect, no required effect missing.

**The mutations** (non-atomic getDifference). "Killed on" counts the sets, on which the mutation shows a fault, which RC2
doesn't show there:

| Mutation | States | Killed on | By |
|---|---|---|---|
| `bfail_seeded_no_relay` | 11 944 173 | 4 of 27 | a loss |
| `cancel_without_reset` | 18 708 905 | 27 of 27 | a loss |
| `gate_ignores_held` | 18 778 033 | 2 of 27 | a loss |
| `guard_forgets_other_instance` | 21 594 822 | 5 of 27 | a duplicate, more deliveries of a dual-routed update on 2 |
| `guard_from_commit` | 21 183 000 | 5 of 27 | a duplicate, more deliveries of a dual-routed update on 2 |
| `i6_ends_during_relay` | 20 170 209 | 1 of 32 | a loss |
| `i6_limit_at_continuation` | 13 901 884 | 8 of 32 | a loss |
| `i6_new_session_ignored` | 19 949 797 | 4 of 32 | a loss |
| `i6_only_continued_sessions` | 19 964 513 | 5 of 32 | a loss |
| `i6_passed_in_scope_only` | 20 053 718 | 8 of 32 | a loss |
| `i6_received_again` | 20 023 927 | 4 of 32 | more deliveries of a dual-routed update |
| `identity_ignores_edit_date` | 21 417 911 | 4 of 27 | a loss |
| `identity_uses_have_message` | 20 030 928 | 14 of 27 | a loss |
| `journal_erased_at_close` | 19 891 018 | 25 of 27 | a loss |
| `markers_ignored` | 30 437 359 | 27 of 27 | an impossible cell, a loss on 14 |
| `no_clean` | 35 480 290 | 27 of 27 | an impossible cell, a loss on 14 |
| `no_relay` | 5 914 236 | 27 of 27 | a loss, an impossible cell |
| `no_seed` | 544 799 049 | 5 of 27 | a duplicate |
| `old_rule` | 19 747 797 | 26 of 27 | a loss |
| `oldseq_dropped` | 20 076 956 | 8 of 32 | a loss |
| `oldseq_unrestricted` | 20 015 844 | 4 of 32 | more deliveries of a dual-routed update |
| `orphan0` | 41 878 769 | 27 of 27 | a loss, an impossible cell |
| `queued_bit_common_only` | 18 722 019 | 3 of 27 | a duplicate |
| `record_ttl_expires` | 56 948 200 | 27 of 27 | a loss, an impossible cell |
| `relay_after_enqueue` | 17 635 781 | 27 of 27 | a loss, an impossible cell |
| `relay_not_fifo` | 33 095 981 | 0 of 27 | survives, harmless (`SURVIVORS`) |
| `release_not_awaited` | 96 506 266 | 27 of 27 | a loss, an impossible cell |
| `s_rule_successor` | 18 405 913 | 26 of 27 | an impossible cell, a loss on 15 |
| `subscribe_not_atomic` | 67 662 795 | 27 of 27 | a loss |
| `successor_drops_postponed` | 26 515 739 | 27 of 27 | a loss |
| `successor_saves_state` | 22 630 396 | 1 of 27 | a loss |

30 of 31 are killed, each of `MUST_KILL_BY_DELIVERY` by the wrong delivery named there. `relay_not_fifo` survives on every
set, also with three updates and three sessions of A, for the documented reason: B orders the copies by PTS, QTS and seq
and decides a skipped one by its identity (I5). `no_seed` is killed only by the sets with an update without an identifier
(`u`, `us`): the other kinds have an identity, by which TDLib or the server drops the repeat, whatever the size of the
set. `successor_saves_state` is killed only by `m1,q1` with a failure of B: an update with a PTS comes again as a
copy of the relay and is delivered by I5, one with a QTS doesn't (its old copy is dropped).

## Residue of round 3 (2026-12-22): F4, a session of B, which continues nothing

**The defect.** B forces a getDifference for every session, which it continues, and repeated one, during which a session
was continued. When such a getDifference passed the seq of a container on its way in a session of B, which continues
nothing (S_2 wasn't handed over, or the server refused the continued one and B opened a new session_id), the container
came with an old seq, and its callback query was dropped, because I6 processed only containers of continued sessions and
relay copies. The option `--replaced` models such a session. With the rules of the review of round 3 (the probe with
`--attribute`, `<item>@rc2` after a getDifference forced by RC2, `@gap` after another one):

| Set with one replaced session | Losses before, atomic; non-atomic | Now |
|---|---|---|
| `cs1`, three sessions | `@rc2` in 6 final states, `@gap` in 21; 6 and 22 | none |
| `us1`, three sessions, dual routing | 8 and 46; 8 and 47 | none |
| `m1,cs1` | 59 and 117; 62 and 126 | none |
| `m1,us1`, dual routing | 59 and 160; 62 and 169 | none |

The `@gap` ones are the getDifference, which the `new_session_created` of the new session itself forces, and the first one
of B, when the server refuses `#0`: vanilla TDLib runs them too, but here they are a part of the switch.

**The alternatives.** (a) Without the repetition only: the getDifference forced by each continuation still passes such a
container, and the limit of I6 isn't known, so a dual-routed update is delivered twice in the normal phase (B1). (c) To
learn the limit without a getDifference (`updates.getState`): the forced getDifference still passes the container; it
also needs a request, whose effect on the updates of a bot isn't documented. (b) To process such a container, if the
instance never received it: the seq is moved past a container, which wasn't received, only by a getDifference, so the
instance remembers these seqs (`I_PASS`; `PassedSeqRanges` in the code), and a container with an old seq is processed
once, if its seq is among them, whatever session it comes from. This is exact: it neither loses nor duplicates, also for
updates without an identifier, and it needs neither the source of a container nor the limit against duplicates, so the
repetition is needless (a) and was removed with the exception for the old instance (N1): the variant
`getdifference_repeated` loses and duplicates nothing more or less.

**The scope.** The limit remains only to leave normal work as in vanilla TDLib. The scope is open from the start of the
relay (in B from its start), a continuation and a new session of B in place of one, which it doesn't continue, until a
getDifference requested after the last of these events is answered without the relay. So also the getDifference of a PTS
gap in the pause or the overlap loses nothing now, and a dual-routed `us` created in the switch is delivered once
(`switch_repeats`; before up to twice): only a copy, which A received before the guard started, can be repeated by B
(`us1 normal-AA` = 2, K3).

| Configuration (RC2, `--attribute`) | States | Final states | Losses (before the fix) |
|---|---|---|---|
| `m1,m2,cs1` atomic | 255 461 | 3 422 | `cs1@gap` in 44 (100) |
| `m1,m2,cs1` non-atomic | 635 686 | 6 185 | `cs1@gap` in 67 (101) |
| `m1,m2,us1` dual routing, atomic | 1 432 049 | 18 702 | `us1@gap` in 74 (168) |
| `m1,m2,us1` dual routing, non-atomic | 4 600 606 | 37 400 | `us1@gap` in 101 (169) |

`@rc2` now also covers a getDifference, which ended in the switch; there is none. Without attribution the 44 final states
of `m1,m2,cs1` atomic are 29 of B after the switch (`A7`, `B5`) and 15 of A after a cancel (`C`).

| Mutation | What it removes | Killed by (non-atomic) | Mutation of the code (continuation-test) |
|---|---|---|---|
| `oldseq_dropped` | I6 | loss in every set with `cs`, `us` | `TM5` |
| `oldseq_unrestricted` | the scope and the identity (P8) | `us` delivered 2-3 times | `TM6` |
| `i6_received_again` | the identity: every container with an old seq in the scope (the defect B1) | `us` delivered twice in the normal phase of B and in the switch | `TM56` |
| `i6_only_continued_sessions` | sessions, which continue nothing (F4) | loss only in the sets with a replaced session (12 to 122 final states) and as `@rc2` in `m1,m2,cs1` | `TM57` |
| `i6_new_session_ignored` | the scope opened by a replacement | loss only in the sets with a replaced session (14 to 79) | `TM58` |
| `i6_ends_during_relay` | the scope kept open by the relay | `cs1@rc2` in 52 of `m1,m2,cs1` | `TM59` |
| `i6_passed_in_scope_only` | the seqs passed before the scope opened | loss in every set with `cs`, `us` | `TM60` |
| `i6_limit_at_continuation` | the getDifference after the last event | loss in every set with `cs`, `us` | - |

The mutations `i6_no_getdifference_after_continuation`, `i6_getdifference_not_repeated`,
`i6_first_continuation_forces_only` (B1) and `old_instance_repeats_getdifference` (N1) of the rounds 2 and 3 were of
rules, which don't exist anymore; `i6_received_again` shows the defect of B1, and the variant `getdifference_repeated`,
that the one of N1 can't come back.

**Bounded configuration** (`model_check.py`, 3 jobs, 967 seconds): 766 configurations, 86 845 845 states; passed; 30 of
31 mutations are killed (`relay_not_fifo` survives, above); the matrix: 103 of 104 cells visited, nothing impossible.

**The race in normal work: a deferred option.** Vanilla TDLib drops a container, which a getDifference passed, at any
time, without any handover. The variant `i6_always` (I6 in every instance at any time) loses no update in a container with
a seq in any set, also not in `m1,m2,cs1`, and duplicates nothing more than RC2. It isn't the rule of the code, because it
changes TDLib in normal work; it is deferred, not a part of RC2.
- The cost is small: `UpdatesManager` keeps the passed seqs always, so only the condition of the scope in
  `need_process_old_seq_updates` would go, with a filter of the kinds of updates (est. about 10 lines).
- The benefit is probably small. In the logs of a production bot (10.5 hours of 2026-12-19) the seq grew by 2 095, about
  200 an hour, while the bot received 93 328 callback queries, so at least 97 of 100 callback queries came without a seq
  (est.: one query in a container), and nothing shows, that any came with one; the seq of the test bots of
  `docs/hot-handover/evidence/live-2026-12-07` is always 1. The code of TDLib doesn't exclude it.
- The risk: an old container can also have updates, which the answer of getDifference returned or made obsolete, for
  example a former name of a user, and which updates the Telegram server puts into containers with a seq isn't known. Only
  the four kinds of queries with an identifier (callback, inline, shipping and pre-checkout queries), whose repeats the
  server drops, could be processed in normal work without a risk of a duplicate or of an obsolete state.

## Review of round 3 (2026-12-22)

L1: the code kept only the common PTS and QTS of B at the cut state until its authorization, not PTS of channels and
the date, which the model gives B' from S (`start_b`); the model couldn't show it, because no channel item is reachable
only by `getChannelDifference`. The code now keeps them too (td-patch 0008, `UpdatesManager::keeps_cut_update_state`),
checked by continuation-test W30 with `TM54` and `TM54b` (row "the second attempt B' starts from the cut state S" below).
F3: `model_check.py` pins the losses of `GAP_SEQ_SETS` to the exact final states (`GAP_SEQ_LOSSES`): a change, which
makes the race lose in more final states, fails section 1. F4: fixed in the residue of round 3 (below).

## Round 3 of the final verification (2026-12-21): N1, no extra getDifference in the old instance

**The defect.** The fix of B1 (round 2) repeated a getDifference, during which a session was continued, in every
instance. It ran also in A, when A took back its released `#0` after a cancel, while a getDifference of its own ran:
one more getDifference than vanilla TDLib runs, and an update without an identifier in a container with a seq, which
the server created during it on A's own session `S1` (which continues nothing), came with an old seq and was dropped:
the mechanism of the rejected alternative (1) below. The model had the repetition in A, but no set judged it: A
repeats only with a PTS gap (`m1,m2`), and those sets had no update in a container with a seq.

**The fix (td-patch 0008).** An instance, which released its `#0` (`xrelease_first_main_session`,
`UpdatesManager::on_release_first_main_session`), repeats no getDifference: after it takes back `#0` after a cancel, or
continues the `#0` of a next instance, which failed twice, the limit of I6 is the seq of its next getDifference (K3, as
before B1; the line `Process the containers with an old seq from the continued sessions until the next getDifference:
the old instance runs no extra one`). B never released its `#0` and still repeats (R12b, R12c and the start of B need
it). Only `UpdatesManager::on_continued_session` moves the generation of the limit (from
`Session::continue_handed_over_session` through `Td::on_continued_session`), and RC2 adds only two getDifference calls:
updatesTooLong of a continued session of a closed instance, never for the session released at the cut (in A only after
two failures of the next instance, when its new `#0` continues the `#0` of the failed one: the getDifference, which
vanilla TDLib runs after `new_session_created` of a new `#0`, and which Td ignores while one runs), and the repetition,
now never in an instance, which released its `#0`, also in a later handover, in which the former next instance is the
old one. The repair of one PTS of 0005 is no getDifference. The model has no repairs: a gap is filled by a getDifference or
by the missing update; the answers to repairs in a handover, and the clean point, which waits for them (since
2026-12-23), are played by W38, W38b and W38c of `handover/all_orders.h`.

**The model.** `difference()` repeats only in B; the mutation `old_instance_repeats_getdifference` is the code of
round 2. With `--attribute` (`Model(attribute=True)`) a lost update in a container with a seq, which an instance
dropped as old, is reported as `<item>@rc2`, if a getDifference of that instance, which RC2 forced (updatesTooLong of a
continuation of B) or repeated, was answered after the update was created and before the drop, else as `<item>@gap`
(the flags cost states). `model_check.py` runs the sets `GAP_SEQ_SETS`, `m1,m2,cs1` and `m1,m2,us1` with dual routing,
atomic and non-atomic, with it in the bounded run: a loss `@rc2` or a loss, which isn't a drop, fails section 1; the
losses `@gap` are the race of vanilla TDLib (below) and are printed; the mutation runs on them too:

| Configuration (RC2, `--attribute`) | States | Final states | Losses |
|---|---|---|---|
| `m1,m2,cs1` atomic | 244 322 | 3 568 | `cs1@gap` in 100 |
| `m1,m2,cs1` non-atomic | 949 400 | 3 897 | `cs1@gap` in 101 |
| `m1,m2,us1` dual routing, atomic | 1 301 128 | 19 978 | `us1@gap` in 168 (dual routing max `us` = 2) |
| `m1,m2,us1` dual routing, non-atomic | 6 853 584 | 22 260 | `us1@gap` in 169 |
| `old_instance_repeats_getdifference`, `m1,m2,cs1` non-atomic | 950 629 | 3 925 | `cs1@rc2` in 6 (killed) |
| `old_instance_repeats_getdifference`, `m1,m2,us1` dual routing, non-atomic | 6 859 131 | 22 355 | `us1@rc2` in 12 (killed) |

Its shortest example is that of the verifier: `#0` released, `m2` delivered to A before `m1` (a PTS gap), A's
getDifference requested, the cancel (A takes back `#0`), the answer, the repetition requested, `cs1` created on `S1`,
the repetition answered with the seq of `cs1`: `cs1` comes old on A's own `S1` and is dropped.

**The losses of the race of vanilla TDLib.** Without attribution RC2 loses `cs1` of `m1,m2,cs1` in 78 final states
non-atomic (862 928 states) and in 77 atomic (231 074 states), `us1` of `m1,m2,us1` with dual routing in 142 non-atomic
(6 064 109 states) and in 141 atomic (1 197 389 states). A probe of round 3 (in the scratch work of the verification,
not in the repository) recorded the drop of the lost update and the trigger of the getDifference, which made its
container old, and replayed every lost path in vanilla single-instance TDLib: the model's instance A after `Preparing |
cancel` (no relay, no released session, no continuation, so the rules of vanilla TDLib) with the same creations and
routing of the server, getting each push when the server sent it to either instance, and running the getDifference of
the dropping instance at the same moments (a request only where it needs one: the first getDifference of B and the ones
forced at its resize are left out):

| Set (RC2, A's repetition off) | Lost finals | Dropped by A (its own session) | Dropped by B (continued session above the limit) | Vanilla loses it, same arrival order | Vanilla loses it, arrival order of the dropping instance |
|---|---|---|---|---|---|
| `m1,m2,cs1` non-atomic | 79 | 57 | 22 | 77 | 79 |
| `m1,m2,cs1` atomic | 77 | 57 | 20 | 74 | 77 |
| `m1,m2,us1` dual routing, non-atomic | 143 | 111 | 32 | 141 | 143 |
| `m1,m2,us1` dual routing, atomic | 141 | 111 | 30 | 138 | 141 |

(The probe's own flags split a few final states: 79 instead of 78, 143 instead of 142.) Every loss is made old by a
getDifference, which fills the PTS gap of `m2` before `m1`, never by one, which RC2 forced or repeated: the update is
created during it, its container comes after the answer or is postponed during it, and its seq is at most the seq of the
answer. The few losses, which vanilla TDLib doesn't show with the same arrival order, are of B: B gets `m2` on its own
session before the relay copy of `m1`, which A received while closing and only copied, so B has a gap, which a single
instance wouldn't have at that moment; vanilla TDLib with the same server schedule loses the update too, when the
connection of `S1` delivers `m1` after `S0` delivered `m2` (the replay with the arrival order of B), so the relay acts
as a slower connection, and the loss is the same race. No rule of RC2 drops these updates: no getDifference of RC2, and
above the limit I6 drops as vanilla TDLib does. The non-atomic getDifference is no artifact: its answer has the seq of
the server when it processes the request, which a container created after the request has, and a push on another
connection, or one postponed during the getDifference, is handled after the answer. The race needs an update without a
PTS or QTS: a message has a PTS, which TDLib handles by itself also in a container with an old seq
(`UpdatesManager::on_pending_updates`), so the race can't explain the two messages 149421624/625 of the report (5.1),
which have PTS 955-956 and of which no push came; their explanation stays with the report (H-e2: the getDifference
omitted them).

**Bounded configuration** (`model_check.py`, 3 workers, 823 seconds): 678 configurations, 98 725 707 states; passed. The
sets of round 2 have the same states as before, except where A repeated a getDifference: `m1,m2` non-atomic 53 514
states (53 598 before), with `--toolong` 643 866 (646 506); 29 of 30 mutations are killed (`relay_not_fifo` survives,
above); the matrix: 103 of 104 cells visited, nothing impossible.

## Round 2 of the final verification (2026-12-21): B1, the limit of I6 at the resize of B

**The defect.** Since stage 5 the limit of I6 is the seq of the first getDifference, which started after the last
continuation, and only the first continued session of a closed instance forced one (updatesTooLong). When B continues
several sessions at its resize, Td can handle the continuation of `#1`, its updatesTooLong (the getDifference starts)
and only then the continuations of `#2..`, each of which moves the required getDifference past the running one: the
limit waited for an unrelated getDifference, and a dual-routed update without an identifier in a container with a seq
could be delivered twice in the normal phase (P8). The model didn't show it: it continued every session of the resize
in one step before the forced getDifference. In non-atomic runs it showed `us1 normal-BB` = 2 already with two
sessions (a getDifference of B in flight at the resize absorbs the forced one), which the judgement hid by comparing
only the atomic RC2 with the variant `i6_unbounded`.

**The model now.** The resize continues the sessions `#1..` of the table in their order, one step each, and every step
forces a getDifference (the code: every continued session of a closed instance sends updatesTooLong, which Td ignores
while a getDifference runs); a getDifference, during which a session was continued, is followed by one more
(`UpdatesManager::after_get_difference`; since round 3 only in B); B becomes normal only after the last continuation.
The final drain arms a getDifference it requests, as the request step does. The set `us1` with three sessions of A and
dual routing is in the bounded run. Section 1 requires that RC2, atomic and non-atomic, delivers a dual-routed `us`
created in the normal phase of B once, and section 4 kills a mutation by such a duplicate:

| Mutation | What it removes | Killed by (`model_check.py`, section 4) | Mutation of the code, killed by continuation-test |
|---|---|---|---|
| `i6_no_getdifference_after_continuation` | both rules: the code before the fix | `us1` normal-BB delivered twice in `m1,us1` (dual routing) and in `us1` (three sessions) | `TM31`: R12b, R12c (Q delivered twice) and the start of B (S_0 continued during its first getDifference: no limit) |
| `i6_getdifference_not_repeated` | the repetition of a getDifference, during which a session was continued | the same in `m1,us1` and `us1` (three sessions) | `TM32`: R12b and the start of B |
| `i6_first_continuation_forces_only` | the getDifference forced by every continued session but the first | the same in `us1` (three sessions) only: it needs a session continued after the forced getDifference ended | `TM33`: R12c |

The example of `i6_no_getdifference_after_continuation` in `us1` with three sessions is the order of B1: `B resizes:
continues S1`, `B getDifference request`, `B continues S2`, `B getDifference answer`, `B is normal`, `create
us1->S1+S2`, `end`: `us1` is delivered twice.

**Rejected alternatives.** (1) A getDifference started by every continuation, also of the session `#0`, which A takes
back after a cancel: a getDifference of A makes an update in a container with a seq, which is in flight on A's own
session `S1`, old, and it is lost (`m1,us1` atomic: loss of `us1` in 35 final states). So the session released at the
cut still forces nothing, as before: B starts with getDifference anyway, and after a cancel the limit of A waits for its
next getDifference (the residue K3 `normal-AA`, documented). The repetition below reached the same loss by another path
in A, which took back `#0` while a getDifference of its own ran (N1 of round 3): since round 3 it runs only in B. (2)
The limit from the first getDifference, which started after the hand-over of every continued session (the proposal of
the final verification): the server parks pushes in a session, which is handed over and not yet continued (T1), so a
getDifference, which ended before the continuation, gives a limit at most the seq of the instance at the continuation,
and a container created in between is dropped, as the mutation `i6_limit_at_continuation` shows by a loss.

**Bounded configuration** (`model_check.py`'s judgement, 3 workers, 671 seconds): 656 configurations, 80 060 422
states; passed. RC2, states / final states, atomic | non-atomic: `m1,us1` with dual routing 87 758 / 1 225 | 279 930 /
1 225 (the non-atomic run had 201 938 / 2 131 before); `us1` with three sessions and dual routing 17 488 / 323 | 45 665
/ 323; `us1 normal-BB` is 1 for RC2 in all four, and 2 for the variant `i6_unbounded` in both sets with `us1`. 29 of 30
mutations are killed, `relay_not_fifo` survives (above); the matrix: 103 of 104 cells visited, nothing impossible.

## Results of stage 7 (2026-12-21): the sets of `--full` with the rules of stage 5

**Bounded configuration** (`model_check.py`, 4 jobs, 407 seconds): 569 configurations, 56 280 490 states; passed.

**The sets, which only `--full` has**, RC2 as specified (states / final states; judged by the rules of section 1 of
`model_check.py`, one job at a time, because a full run with 4 workers was killed for lack of memory twice):

| RC2, set | atomic | non-atomic | Result |
|---|---|---|---|
| `m1,m2,c1` | 133 453 / 1 147 | 321 745 / 2 369 | exactly once |
| `m1,m2,m3` | 362 455 / 2 877 | 855 842 / 5 931 | exactly once |
| `m1,m2,c1`, three sessions of A | 423 389 / 2 554 | 983 836 / 4 897 | exactly once |
| `m1,e1,c1` | 183 206 / 1 827 | 407 422 / 3 453 | rollback across the instances in 246 / 409 final states (K1) |
| `m1,e1,m2` | 534 986 / 4 741 | 1 158 446 / 8 964 | rollback across the instances in 880 / 1 461 (K1) |
| `m1,q1,q2` | 124 560 / 983 | 314 209 / 2 103 | exactly once |
| `m1,m2,u1`, dual routing | 843 055 / 7 930 | 2 697 349 / 17 386 | residue: up to 3 deliveries of `u1` (K3) |
| `m1,m2,c1`, a failure of B | 837 059 / 2 876 | 1 972 735 / 6 056 | exactly once (415 628 emergency final states, not judged) |
| `m1,r1,m2` | 146 936 / 2 025 | 320 346 / 3 867 | loss of `r1` in 97 / 444, only through the lifetime of A (K5) |
| `m1,r1,m2`, without the lifetime | 125 005 / 1 831 | 253 181 / 2 979 | exactly once |
| `m1,e1,m2`, a failure of B | 2 937 045 / 12 110 | 6 407 928 / 22 753 | rollback across the instances in 2 415 / 3 936 (K1); 1 230 799 emergency final states |
| `m1,m2,c1`, updatesTooLong in the pause, strict and relaxed clean point | — | 4 348 555 / 29 429 each | exactly once, the same states |

The losses and duplicates of K2 and K4 of stage M are gone (step 3).

**`--full`**, judged by `model_check.py` itself on the results of jobs run with 1-3 workers and kept between runs (a
worker of a large mutation grows beyond 6 GB, and the container has 13.6 GB): 646 configurations, 406 477 682 states,
passed: RC2 on all 26 sets, the matrix (103 of the 104 expected cells visited, nothing impossible), v10.3.5 and
`old_events`, the seven variants, `relay_not_fifo` (survives, harmless) and the mutations `bfail_seeded_no_relay`,
`cancel_without_reset`, `gate_ignores_held`, `guard_forgets_other_instance`, `guard_from_commit`,
`i6_limit_at_continuation`, `identity_ignores_edit_date`, `identity_uses_have_message`, `journal_erased_at_close`,
`markers_ignored`, `no_clean` and `no_relay` on all 26 sets (each killed). Not judged on the sets of `--full`: `no_seed`
on `m1,m2,u1` with dual routing and on `m1,m2,c1` and `m1,e1,m2` with a failure of B (stopped for lack of memory; `u1`
and `us1` with dual routing and `m1,u1` kill it), and `old_rule`, `oldseq_dropped`, `oldseq_unrestricted`, `orphan0`,
`queued_bit_common_only`, `record_ttl_expires`, `relay_after_enqueue`, `release_not_awaited`, `s_rule_successor`,
`subscribe_not_atomic`, `successor_drops_postponed` and `successor_saves_state`, which the bounded run kills: more sets
only add kills to a mutation. Acceptance 6.8.1 of round 3 (above) judged all of them.

## Results of step 3 (2026-12-20)

**Bounded configuration** with the rules of step 3 (`model_check.py`, 4 jobs, 361 seconds under load): 464
configurations, 34 517 895 states, MODEL CHECK PASSED. RC2, states / final states, atomic | non-atomic:

| Set | atomic | non-atomic | Result |
|---|---|---|---|
| `m1,c1` | 9 173 / 138 | 13 198 / 140 | exactly once |
| `m1,u1` | 9 985 / 135 | 14 288 / 136 | exactly once |
| `m1,m2` | 18 311 / 246 | 28 039 / 270 | exactly once |
| `m1,e1` | 23 519 / 338 | 34 364 / 366 | rollback across the instances in 39 / 41 (K1) |
| `m1,q1` | 12 174 / 169 | 17 159 / 171 | exactly once |
| `ch1,m1` | 12 105 / 184 | 15 828 / 186 | exactly once |
| `m1,cs1` | 12 174 / 169 | 17 159 / 171 | exactly once |
| `u1,m1` dual routing | 82 931 / 822 | 133 313 / 835 | residue: up to 3 deliveries (K3) |
| `m1,us1` dual routing | 84 730 / 1 127 | 148 129 / 1 153 | residue: up to 2 deliveries (K3) |
| `ch1,ch2,m1` | 155 210 / 1 352 | 204 801 / 1 383 | exactly once (K4 fixed) |
| `m1,c1` successor failure | 39 891 / 273 (14 453 emergency) | 66 646 / 277 (24 733 emergency) | exactly once (K2 fixed) |
| `m1,r1` | 7 403 / 185 | 11 731 / 227 | loss of `r1` in 15 / 36, only in the lifetime path (K5) |
| `m1,r1` without the lifetime | 5 853 / 155 | 8 275 / 155 | exactly once |
| `r1,m1` | 3 724 / 115 | 5 134 / 121 | exactly once |

The matrix: 102 cells expected, 102 visited, 0 violations, 0 required effects missing (the new cell: B copies its own
pushes in B2-B4). Mutations (non-atomic, 14 sets): all 22 are killed except `relay_not_fifo`; the new ones
`queued_bit_common_only` (duplicate of `ch1`), `bfail_seeded_no_relay` (loss of `m1` and `c1` after a failure of B)
and `gate_ignores_held` (loss of `r1` without the lifetime). Variants: `bfail_unseeded` loses `m1` and `c1` (13, 10
and 2 final states of `m1,c1` with a successor failure), `a_relay_only` keeps the rollbacks of K1 (28 final states of
`m1,e1`) and loses `r1` also without the lifetime (36 final states), `clean_ignores_getdifference` (the rule of the
code) reaches the same states as the strict clean point with updatesTooLong in the pause (`m1,m2` 359 825, `m1,c1`
122 708) and loses nothing on any set except K5.

The tables below are those of stage M, before the rules of step 3; the full configuration wasn't run again with them
in step 3.

## Results of stage M (2026-12-20)

**Bounded configuration** (`model_check.py`, 4 jobs, 109 seconds): 296 configurations, 19 982 439 states.

RC2, atomic and non-atomic `getDifference` (states / final states):

| Set | atomic | non-atomic | Result |
|---|---|---|---|
| `m1,c1` | 7 963 / 92 | 11 027 / 92 | exactly once |
| `m1,u1` | 8 728 / 92 | 12 045 / 92 | exactly once |
| `m1,m2` | 15 883 / 156 | 23 267 / 168 | exactly once |
| `m1,e1` | 20 140 / 216 | 28 273 / 228 | exactly once; rollback across the instances in 26 final states (K1) |
| `m1,q1` | 10 770 / 119 | 14 624 / 119 | exactly once |
| `ch1,m1` | 10 744 / 130 | 13 840 / 130 | exactly once |
| `m1,cs1` | 10 770 / 119 | 14 624 / 119 | exactly once |
| `u1,m1` dual routing | 60 308 / 402 | 89 888 / 402 | residue: up to 3 deliveries (K3) |
| `m1,us1` dual routing | 63 501 / 547 | 101 596 / 547 | residue: up to 2 deliveries (K3) |
| `ch1,ch2,m1` | 123 000 / 650 | 159 745 / 650 | duplicate of `ch1` in 32 final states (K4) |
| `m1,c1` successor failure | 32 719 / 175 (11 754 emergency) | 51 614 / 200 (19 014 emergency) | atomic: exactly once; non-atomic: loss in 25 final states (K2) |

The matrix: 99 cells expected, 99 visited, 0 violations, 0 required effects missing.

v10.3.5 (`old`) and v10.3.5 with ideal events (`old_events`) lose on every set, in both modes of `getDifference`:
over the 10 sets `old` loses in 9 648 of 17 870 final states (atomic) and duplicates in 1 280, `old_events` loses in
5 491 of 12 214 and duplicates in 1 059; for example `m1,m2` atomic: `old` loses in 464 of 1 074 final states,
`old_events` in 261 of 760. Replacing the timers by events doesn't remove the losses (report, 1.3).

Mutations (non-atomic `getDifference`, the 10 sets without the successor failure; a loss or a duplicate kills only if
RC2 doesn't show it in the same set): all 20 are killed except `relay_not_fifo`.

| Mutation | Killed by |
|---|---|
| `no_relay`, `relay_after_enqueue`, `subscribe_not_atomic`, `successor_drops_postponed`, `cancel_without_reset`, `old_rule`, `orphan0`, `release_not_awaited`, `record_ttl_expires` | losses on every set |
| `no_clean` | loss of `m1`/`m2` (`ch2`) with a gap at the cut; markers handled after the cut |
| `s_rule_successor` | loss of `m1` in `m1,m2` and `m1,e1` (4.12 p. 1) |
| `identity_uses_have_message` | loss of the loaded `m1` (P7) |
| `identity_ignores_edit_date` | loss of `e1` |
| `oldseq_dropped` | loss of `cs1`, `us1` |
| `no_seed`, `guard_forgets_other_instance`, `guard_from_commit` | duplicates of `u1`, `e1`, `ch1`, `ch2` (P1; HandoverDedup from Preparing) |
| `oldseq_unrestricted` | 3 deliveries of a dual-routed `us1` instead of 2 (P8) |
| `relay_not_fifo` | survives: B orders copies by PTS, QTS and seq and decides skipped ones by identity, so the order of the journal changes no delivery |

Variants: `clean_ignores_getdifference` reaches exactly the states of the strict clean point and loses nothing: under
the strict rule a `getDifference` of A can start right after the clean point and cross the cut anyway, so the
relaxation of 4.12 p. 2 is admissible for the model. `i6_vanilla_in_normal` loses `cs1`, `us1` (refinement 3).
`content_keys_kept` (5.3) doesn't remove the residue K3. `newest_version_guard` removes the rollbacks of K1 but loses
`m1`. `queued_bit_all` removes the duplicates of K4 and loses nothing.

**Full configuration** (`model_check.py --full`, 4 jobs, 1 339 seconds): 503 configurations, 191 641 786 states. It
adds the sets `m1,m2,c1`, `m1,m2,m3`, `m1,m2,c1` with three sessions of A, `m1,e1,c1`, `m1,e1,m2`, `m1,q1,q2`,
`m1,m2,u1` with dual routing and `m1,m2,c1` with a successor failure; the largest configuration of RC2 is `m1,m2,u1`
with dual routing and a non-atomic `getDifference`, 1 079 073 states; the largest of all is the mutation `no_seed` on
it, 16 773 070 states in 513 seconds.

| RC2, set | atomic | non-atomic | Result |
|---|---|---|---|
| `m1,m2,c1` | 101 015 / 473 | 169 213 / 539 | exactly once |
| `m1,m2,m3` | 275 449 / 1 199 | 461 273 / 1 456 | exactly once |
| `m1,m2,c1`, three sessions of A | 323 966 / 940 | 527 229 / 1 090 | exactly once |
| `m1,e1,c1` | 135 076 / 784 | 211 810 / 850 | rollback across the instances in 109 final states (K1) |
| `m1,e1,m2` | 397 690 / 2 012 | 616 844 / 2 359 | duplicate of `e1` in 19 (K4); rollback across the instances in 381 / 399 (K1) |
| `m1,q1,q2` | 97 362 / 489 | 170 593 / 577 | exactly once |
| `m1,m2,u1` dual routing | 535 308 / 2 391 | 1 079 073 / 2 732 | residue: up to 3 deliveries (K3) |
| `m1,m2,c1` successor failure | 651 282 / 1 220 (263 221 emergency) | 1 258 137 / 1 717 (507 685 emergency) | loss in 42 / 358 final states (K2) |

Over all 19 atomic and 22 non-atomic configurations of RC2 (2 881 674 and 7 530 443 states): losses only in the paths
of a successor failure (K2: 42 and 383 final states), duplicates only of K4 (51 final states each), rollbacks only
across the instances (K1: 516 and 534), no deadlock, no rollback by one instance. The matrix: 99 of 99 cells visited,
0 violations. v10.3.5 loses in 85 332 of 158 593 final states (atomic) and duplicates in 5 549; `old_events` loses in
43 000 of 101 807 and duplicates in 4 184. Mutations: 19 of 20 killed on the 17 sets, `relay_not_fifo` survives (its
duplicates are those of K4). Variants: as in the bounded configuration; with updatesTooLong the strict and the relaxed
clean point reach the same 2 134 200 states of `m1,m2,c1`; `queued_bit_all` removes the duplicate of `e1` too.

## Open issues of RC2, which the model shows, and their decisions

Decisions of the owner (2026-12-20; the order is: no loss, then no duplicate; each is proven in the model before the
code relies on it), adopted in step 3:

- **K1. Rollback of an edit across the instances: documented, as in v10.3.5.** One instance delivers an edit, which
  it got on its session or from its `getDifference`, before the other one delivers the message as new: the bot gets
  `edited_message` before `message` with the older content. v10.3.5 does the same. A guard by the newest version turns
  it into a loss of the message (`newest_version_guard`). The variant `a_relay_only` (P18: A delivers nothing after the
  commit and only copies) loses nothing of the other items and adds no duplicate, but it doesn't remove K1 (the edit
  is delivered by A before the commit and the message by B after it), and it loses an update from the result of a
  request of A (item `r`: no push carries it, so the relay has no copy, and the `getDifference` of B may omit it). So
  P18 is not adopted.
- **K2. A successor failure while B holds received updates: fixed by the copies of B.** B fails while it holds updates,
  which it received on the continued `#0` and didn't handle yet (in a gap, postponed during its `getDifference`, or in
  the queue of Td). The first candidate, B returning its records unseeded (variant `bfail_unseeded`), still loses: the
  server doesn't send again what B acknowledged, and `getDifference` may omit it. Instead B copies the pushes of its own
  sessions to the relay until it is normal; it never gets its own copies, and its second attempt takes the whole
  journal (td-patch 0008: `UpdatesManager::start_successor_update_relay`); the records B returns stay seeded, so the
  second attempt drops what is in the journal anyway. The mutation `bfail_seeded_no_relay` is the behaviour of steps 1
  and 2 and loses.
- **K3. Dual routing (R4): the documented residue of report 5.3.** An update without an identifier routed to two
  sessions is delivered up to 3 times in a pack with seq 0, also when both sessions belong to A, because each copy goes
  through the relay and HandoverDedup skips only once. In a container with a seq it is delivered once since the residue
  of round 3 (above), because every instance handles a container once; only if A received one copy before the relay and
  the guard started and B gets the other one, twice. v10.3.5 has the same maxima; keeping content keys (5.3) doesn't
  help, and P18 isn't adopted.
- **K4. A channel message or an edit delivered by A before Preparing: fixed by the always-on queued bit.** A delivers
  it from its `getDifference` while its push is still queued for a session of A; after the switch B gets the push
  through the relay or the continued session, and I5 delivers it, because B never sent it; HandoverDedup starts in
  Preparing, after the delivery of A. The server remembers every queued version of a message outside of the common box
  and of an edit always, not only from Preparing (`HandoverDedup::skip_queued_version`, the last 120 seconds, at most
  4096), and an instance skips a version, which the other instance queued. The mutation `queued_bit_common_only` is the
  behaviour of v10.3.5 and steps 1 and 2 and duplicates.
- **K5 (new in step 3). An update from the result of a request of A, which A holds at its close.** The item `r` shows
  it: A holds such an update in a gap; no push carried it, so the relay has no copy, and B's `getDifference` may omit
  it. Fixed by the gate of A: A is closed only after TDLib answered `xrelay_updates` again, when A had no request left
  and held nothing (`Client::check_retired_close`); the mutation `gate_ignores_held` loses. The lifetime of A, a
  logged emergency, closes A also while it holds such an update: the residue, which the sets with the lifetime show and
  the sets with `nolifetime` exclude.

## The model and the code

Each rule of RC2 in the model is a place in the code, and each mutation of the model, which the code can have, is also
a mutation of the code, which a test of the code kills (report, 4.11: the steps of the implementation). The mutations
of the code are run offline in the harness of [handover/](../../../handover/README.md); the results are in
[VERIFICATION.md](../../../VERIFICATION.md).

**Step 1: I5, I6, the deferral at the successor, HandoverDedup from Preparing and the seeded duplicate checkers.**

| Rule of the model (`handover_model.py`) | Code | Mutation of the model | Mutation of the code, which kills it |
|---|---|---|---|
| `skip_old`: a skipped message or edit is decided by its identity: delivered unless the instance sent it (`I_SENT`), not by `I_LOADED` | td-patch 0005: `MessagesManager::skip_old_bot_message_update`, `Message::is_sent_as_update`, set by `send_update_new_message` | `identity_uses_have_message` | `TM2-identity_uses_have_message`: wire S17 (message 72, loaded by `getMessage`) |
| `skip_old`, kind `e`: an edit is known, if this or a newer version was sent (`I_VER`) | the same, `Message::sent_edit_date`, set by `send_update_new_message` and `send_update_message_edited` | `identity_ignores_edit_date` | `TM3-identity_ignores_edit_date` (an edit of a known message is dropped), `TM9-edit_rollback` (an older version is delivered): wire S17 |
| `skip_old`: the rule S (`le_s`) only for a cold start, never for the successor | the same, `UpdatesManager::get_start_pts`, `is_hot_handover_successor` (`xsingle_main_session` at the start) | `s_rule_successor` | `TM1-s_rule_successor`: wire S17 (message 81 and post 93 of the successor) |
| `old_rule`: the former rules "before the first getDifference" and "PTS up to the start of getDifference" | removed from td-patch 0005 | `old_rule` | `TM8-old_rule`: wire S11 (messages 10 and 9), continuation C1 (M5, W5) |
| `receive`: the successor postpones the updates of its first `getDifference` (`I_GDFIRST`) | td-patch 0005: the constructor of `UpdatesManager` (`skipped_postponed_updates_after_start_ = 0` for the successor) | `successor_drops_postponed` | `TM4-successor_drops_postponed`: wire S17 (message 80), continuation C1 (Q4, W7) |
| `old_seq`: the updates without a sequence of a container with an old seq are processed for relay copies and continued sessions (`src` `relay`, `cont`), also in B5 | td-patch 0008: `UpdatesManager::process_old_seq_updates`, called by `on_pending_updates` and `process_pending_seq_updates` for `is_from_continued_session`; `Session::continue_handed_over_session` → `Td::on_continued_session` → `UpdatesManager::on_continued_session`; the relay is step 3 | `oldseq_dropped`, `oldseq_unrestricted` | `TM5-oldseq_dropped`, `TM10-no_continued_notice`: continuation C1 (Q2s, W6); `TM6-oldseq_unrestricted`: wire S17 (a repeated container with seq 2, W28) |
| `hand_over`/`connect`: a continued session drops the `msg_id`s, which the closed Session received (`unseeded` false) | td-patch 0008: `HandedOverSession::duplicate_checkers`, `AuthData::get_duplicate_checkers`/`set_duplicate_checkers` | `no_seed` | `TM7-no_seed`: continuation C1 (Q0, P1) |
| `rc2_prepare`: HandoverDedup starts in Preparing (`w.guard[0] = True`); `rc2_cancel` resets it | `Client::prepare_hot_restart` (`dedup_->start()`), `Client::cancel_restart` and `Client::restart` (`dedup_->cancel(dedup_instance_id_)`), `HandoverDedup::cancel` | `guard_from_commit` | handover-test: `test_dedup` (a delivery before the commit is skipped by the next instance; a cancel forgets the instance's entries) and `test_dedup_calls` (the start in `prepare_hot_restart`, not at the commit; the reset at a cancel) |

**Step 2: `#0` handed over at the cut by facts.**

| Rule of the model (`handover_model.py`) | Code | Mutation of the model | Mutation of the code, which kills it |
|---|---|---|---|
| `rc2_pause`: `#0` gets no new queries from the pause, and the fact "idle" (no query in flight on `#0`) ends it | td-patch 0003: `SessionMultiProxy::excludes_first_session` in `send`, `resize_sessions`, `close_idle_sessions`, `on_query_finished`; `check_first_session_idle` → `NetQueryDispatcher::on_first_main_session_idle` → `xfirst_main_session_idle`; the server: `Client::prepare_first_session_handover` sets `xfirst_main_session`, `check_restart` waits for `is_first_session_idle_` | (P10, not in the model: `#0` is one session there) | `TM11-send_to_first`, `TM13-idle_with_queries`, `TM12-reopen_first`: continuation R0 (W11, W25); `TM19-no_resend`: `hot_inflight` of `test/restart/hot_handover_test.py` (offline the unsent queries of `#0` are sent by other sessions only with `Session::resend_pending_queries`); handover-test `test_first_session_calls` (the server's calls) |
| `rc2_cut`: `#0` is released (`released`), and the commit comes only after the record is published | td-patch 0008: `NetQueryDispatcher::release_first_main_session` → `SessionMultiProxy::release_first_session` → `SessionProxy::release_session` → `Session::release`, answered after `hand_over_session`; the server: `Client::on_restart_retired` → `xrelease_first_main_session` → `on_first_session_released` → `save_restart_database` | `orphan0`, `release_not_awaited` | `TM16-released_not_published`, `TM14-release_answered_early`: continuation R0 (W22, the hold point of `handover/0090-test-only-hold-hooks.patch`); handover-test `test_first_session_calls` (the database is saved only after the answer) |
| the records of the table live until they are continued (no TTL), or no main session is going to continue them; from then on the key of the session is kept as the key of a live Session | td-patch 0008: `HandedOverSessions::erase_expired` (only an expired key, with a line), `continue_handed_over_session`, `add_used_tmp_auth_key_ids`, `is_handed_over_session_needed`; the keys in detail: `key_model.py`, above | `record_ttl_expires` | `TM15-record_ttl_expires`, `TM18-live_keys_not_kept`: continuation W23, W23b |
| `rc2_cancel`: a cancel gives `#0` back to A, whose new `#0` continues the record; while the release is in flight `#0` isn't opened | the server: `reset_hot_restart_options` resets `xfirst_main_session`; td-patch 0003: `is_first_session_held_`, set by td-patch 0008 until the release is answered | `cancel_without_reset` | `TM17-hold_ignored`: continuation R8 (W8); handover-test `test_first_session_calls` (the reset at a cancel, a refused restart, every start and the second failure of the next instance) |

**Step 3: the relay, its markers and clean point, the gate of A, and the decisions K2, K4, K5.**

| Rule of the model (`handover_model.py`) | Code | Mutation of the model | Mutation of the code, which kills it |
|---|---|---|---|
| `deliver`: a push, which a session of A parses after `rc2_pause`, is copied in the same step (`relay[1]`) | td-patch 0008: `Session::on_update` publishes to `UpdateRelay` (`td/telegram/net/UpdateRelay.h`) before `callback_->on_update`, `UpdatesManager::start_update_relay` | `no_relay`, `relay_after_enqueue` | `TM20-no_publish`: continuation R3 (the copies of M63, M65, M66 don't reach B) |
| `b_subscribe`: B takes the journal and becomes the consumer in one step; it handles the copies in order | `UpdateRelay::subscribe` under one mutex, `UpdatesManager::subscribe_to_update_relay` at `init_state` | `subscribe_not_atomic`, `relay_not_fifo` (survives) | `RM2-subscribe_not_atomic` and `RM1-publish_without_mutex`: `relay-test` under ThreadSanitizer; `TM24-no_subscription`: continuation R3 |
| `rc2_clean`: the clean point after the markers came through the path of the pushes and nothing is held (a running `getDifference` isn't waited for: variant `clean_ignores_getdifference`) | td-patch 0008: `NetQueryDispatcher::send_update_relay_markers`, `SessionMultiProxy::send_update_relay_marker`, `UpdatesManager::check_update_relay_clean`, `MessagesManager::has_held_channel_updates`; the server: `Client::on_relay_clean`, `can_finish_restart_pause` | `no_clean` | `TM21-clean_at_once`: continuation R3 (W1: xrelay_updates answered while A holds M62); `SM14-pause_without_relay_clean`: handover-test; `TM22-markers_ignored` survives offline (the order of the queue between the Sessions and Td can't be controlled without the hold points H2, H3) |
| the deliveries of B in B1-B4 are copied too (K2) | `UpdatesManager::start_successor_update_relay`; `UpdateRelay::remove_instance` keeps the journal while A publishes | `bfail_seeded_no_relay` | `TM23-successor_no_copies`: continuation R3 (the journal counts 3 copies, not B's own Q67); `RM4-own_copies_taken`, `RM5-erase_with_producer`: `relay-test` (the journal kept for the second attempt, the own copies never taken back) |
| `rc2_gate` waits until A holds nothing (K5) | `Client::check_retired_close` asks `xrelay_updates` again and closes after the answer (`on_retired_relay_clean`) | `gate_ignores_held` | `SM16-gate_without_relay_check`: handover-test |
| `qball`: the queued bit of channel messages and versions of edits (K4) | `HandoverDedup::skip_queued_version`, `on_version_queued`, `Client::process_new_message_queue` | `queued_bit_common_only` | `SM19-no_version_bit`: handover-test (`test_queued_versions` and the checks of the sources) |
| `rc2_cancel` erases the relay | `Client::reset_hot_restart_options` (`xrelay_updates` empty), `UpdatesManager::stop_update_relay` | `cancel_without_reset` (for `#0`) | `SM17-cancel_keeps_relay`: handover-test |

What `#0` and `#1..#18` of A received before the cut and didn't process is dropped by B's seeded continued sessions as
a repeat, and B gets it from the relay (since step 3).

Not modeled in the code tests: `relay_not_fifo` (survives in the model: the order of the journal changes no delivery);
the hold points H1, H3 and H5-H9 of report 6.6, which would enumerate the orders of the relay on real threads, are not
implemented (H2 and H4 are, see stage 5): the relay is checked under ThreadSanitizer as a component (`relay-test`), and
with real TDLib in R3, R9-R11, R12-R12c and the end-to-end test.

**Stage 5: the fixes of the review of the implementation.** Each rule was added to the model, and the mutation, which
removes it, is killed by a loss in the bounded run (`model_check.py`, section 4):

| Rule of the model | Code | Mutation of the model | Mutation of the code, which kills it |
|---|---|---|---|
| the clean point waits for the relay markers (I4 (a)) | `UpdatesManager::check_update_relay_clean`; the hold point H2 of `handover/0090` | `markers_ignored` (loss of `m1`, `m2`) | `TM22-markers_ignored`: continuation R10 (xrelay_updates answered while M80 is held) |
| the second attempt B' starts from the cut state S | the successor keeps `retired_qts_` at the cut state and saves nothing until `xsuccessor_authorized` (`UpdatesManager::init_state`, `on_successor_authorized`), also PTS of channels (`MessagesManager::set_channel_pts`, `save_kept_channel_pts`) and the date (`UpdatesManager::set_date`, `keeps_cut_update_state`; review of round 3, L1); the server sends it at the authorization of the Client | `successor_saves_state` (loss of `q1` in `m1,q1 bfail`; the channel part isn't killed in the model: Not modeled) | `TM25-successor_saves_state`: continuation R9; `TM54-successor_saves_channel_pts`, `TM54b-successor_saves_date`: continuation-test W30; `SM30-successor_authorization_not_reported`: handover-test |
| the journal is kept after the close of A for the second attempt (4.8 row 6) | `UpdateRelay::remove_instance` (`may_resubscribe_`) | `journal_erased_at_close` (loss of `m1`, `c1`) | `RM13-erase_before_second_attempt`: relay-test; `TM26-journal_erased_at_close`: continuation R9 |
| I6 by the identity of a container, its seq, in the switch, up to the seq of a getDifference requested after the last event, which opened its scope (the residue of round 3; before: only for relay copies and continued sessions) | `PassedSeqRanges`, `UpdatesManager::need_process_old_seq_updates`, `start_processing_old_seq_updates`, `after_get_difference`; `Session::on_new_session_created` | `i6_limit_at_continuation` and the mutations of the residue of round 3 (above) | `TM5`, `TM6`, `TM56`-`TM60` (the residue of round 3); `TM27-i6_unbounded`: continuation R11 (Q97 above the limit processed) |
| a failure of B before its authorization only, while A is alive | `ClientManager::hangup_shared` (`is_client_authorized_`), the routing after `connectionStateReady`, which reaches the Client only after its authorization | (the cell `A4 E16` is required, `A6 A7 E16` allowed) | — |

The review finding, which proposed to end I6 at the first container processed in sequence (S7), wasn't adopted: a
forced `getDifference` after the continuation can make a later container of the backlog old, which that rule would drop
(the model's `getDifference` reads the seq of the server, and the set `cs1,cs2` shows the loss); the limit above keeps
the backlog. The race of vanilla TDLib with two containers with a seq (below) stays outside the switch.

**Step 4: the end-to-end test of the decisions with the real server** (`test/restart/continuation_test.py`, report
6.7). The rules above are driven with every kind of update of the model (`m`, `e`, `q`, `c`/`u` as chosen inline results
and poll states, `ch`) through the real server, both TDLib instances and the fake DC, at the boundaries of the model's
events, which the fake DC holds by facts:

| Event of the model | How the end-to-end test holds it | Scenario |
|---|---|---|
| `rc2_pause` with a push held in a gap, `rc2_clean` waiting (W1) | `hold updates.getDifference` and `mpush-gap`; the pause doesn't end, until the test answers the `getDifference` | `kinds` |
| a push queued for a session without a connection in the cut, `#0` released (`release0`) | `*push-offline` to `k0`-`k2` | `kinds`, `cancel_cut` |
| `b_subscribe` and copies during B's first `getDifference` (W7) | the first `getDifference` of B held by `release-held` | `kinds` |
| pushes parked in A's sessions after its close, `continue` by B | pushes right after the close line, before B continues | `kinds` |
| `rc2_gate` by the lifetime with a held message, whose `getDifference` never returns it (K5, W10) | `retired_lifetime_seconds`, `mpush-gap ... omit` | `lifetime` |
| `rc2_cancel` in the pause and after `release0` (W8) | `ignore_relay_clean`, `ignore_database_saved` | `cancel_pause`, `cancel_cut` |
| `bfail` twice (4.8 row 7) | `fail_successor_init=2` | `successor_failure` |
| the rule S at a cold start (W27) | `rpush` of an old message after a restart of the server | `cold_start` |

The server mutations of 6.7 (`stage23/emut4.py` of the workflow, VERIFICATION.md, "Step 4 of RC2"): `relay_not_sent`
(the model's `no_relay`) loses the held message of `lifetime`; `guard_from_commit` (the model's `guard_from_commit`)
delivers chosen inline results twice in `kinds`; `first_session_not_sent` and `cancel_without_reset` stop the
handover or the cancel; `gate_without_routing` and `release_not_awaited` aren't observable offline end to end and are
killed by `handover-test`, `hot_handover_test.py` and `continuation-test` R0.

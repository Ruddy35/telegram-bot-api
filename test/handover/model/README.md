# The exhaustive model of the switch of a hot handover

`handover_model.py` explores every order of the events of the switch of a hot handover, with no time at all, and
checks each final state with the oracle "every update created by the server reaches getUpdates exactly once".
`model_check.py` runs the configurations below, asserts the criteria and exits with a non-zero code on a failure. It
needs Python 3 and its standard library only.

```
python3 test/handover/model/model_check.py            # the bounded configurations, about 2 minutes; in test/run_all.sh
python3 test/handover/model/model_check.py --full     # also three updates and three sessions of A; about 20 minutes
python3 test/handover/model/model_check.py --examples # with an interleaving of each finding
python3 test/handover/model/handover_model.py m1,u1 --nonatomic --mutation no_seed --examples   # one configuration
```

The model proves the logic of a scheme, not its implementation: the TDLib components, the wire tests with the fake
DC and the end-to-end tests check the code.

## What is modeled

**Designs.**

| Design | Meaning |
|---|---|
| `old` | v10.3.5: the cut and the close of A after a quiet wait, which is time and therefore modeled as "at any moment"; B has a new `#0` of its own; A is closed offline with `#0` orphaned and `#1..` continued without seeded duplicate checkers; the 0005 rules "before the first getDifference" and "PTS up to the start of getDifference", known = loaded or delivered; HandoverDedup from the commit |
| `old_events` | v10.3.5 with every timer replaced by its ideal fact: the cut and the close wait until the mailbox of A is empty |
| `rc2` | "relay and continue" (report, section 4) with the corrections of 4.12: HandoverDedup from Preparing; the relay and the markers from Pausing; the cut after the clean point (markers handled, nothing held, no running getDifference) and the idle `#0`; network-off, retirement with the saved state S, `#0` released by the fact of its published record, the commit; A closed with the network on after the routing to B; every main session continued exactly once with seeded duplicate checkers; the identity rule I5 (the S rule only for a cold start, never for the successor); I6 for relay copies and continued sessions |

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
| `ch<k>` | a message of a channel, channel PTS | HandoverDedup only |

**Paths of failure** (report, 4.8): a cancel in Preparing, Pausing and the cut (with `#0` taken back by A), the
lifetime of A, a successor failure and its second attempt (`bfail`, the second failure is an emergency final state,
counted but not judged), a record that expires (`record_ttl_expires`), a late release (`release_not_awaited`).

**Not modeled**: deleted messages, "too old", unknown users or chats, results of requests with updates, a channel that
loses access (W20), the counted limit of the relay journal, a failure of B after its resize, two hops of a push
(Session → Td → UpdatesManager are one FIFO mailbox), a mailbox of B (B handles a push when it is delivered), connections
of A, which close one by one at the cut (they close at once), an edit merged into its message by `getDifference`.

**A race of vanilla TDLib outside of the switch.** If the server puts updates without a sequence into a container with
a seq and `getDifference` doesn't return them, a `getDifference`, which overtakes such a container in the queue of Td,
makes it old and drops them in any TDLib. The sets with `cs`, `us` have one container with a seq, so this race of the
normal operation can't happen in them; the option `--toolong` (updatesTooLong to A in Pausing) shows it with `m1,cs1`.

## The oracle

In every final state each item is delivered exactly once. Items routed to two sessions are judged separately as the
residue R4, by the class of the routing (`normal-`/`switch-` and the owners of both sessions, `A`, `B`, `T` a record
in the table). An edit delivered by one instance after a newer version of its message delivered by the same instance is
a rollback; across the instances it is counted separately (K1). A state without successors, which is not final, is a
deadlock. The matrix "state × event" (report, 6.4) is checked over the configurations of RC2: every visited cell and
effect must be expected, every required effect must be visited.

## The matrix: refinements of 6.4

`EXPECTED_CELLS` in `handover_model.py` holds 99 cells of A, B and the sessions σ0 (`#0`) and σk (`#1..`). The `·`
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

## Results (2026-12-20)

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

## Open issues of RC2, which the model shows

- **K1. Rollback of an edit across the instances.** B delivers an edit, which it got on `#0` or from its
  `getDifference`, before A delivers the message as new from its own session: the bot gets `edited_message` before
  `message` with the older content. v10.3.5 does the same (168 final states of `m1,e1`). A guard by the newest version
  would turn it into a loss of the message; A delivering nothing after the commit (P18) is the candidate.
- **K2. A successor failure while B holds received updates.** B fails while it holds updates, which it received on
  the continued `#0` and didn't handle yet: in a gap (`m1,m2,c1`, atomic) or postponed during its `getDifference`
  (`m1,c1`, non-atomic); in the code also the queue of Td. The record returned by B carries seeded duplicate
  checkers, so the second attempt drops their repeats, and its `getDifference` may omit them. 4.8 row 6 says "no
  loss"; it holds only for pushes copied by A. Row 5 (B fails before it subscribes) holds: B has no session before it.
- **K3. Dual routing (R4).** An update without an identifier routed to two sessions is delivered up to 3 times in a
  pack with seq 0 and up to 2 times in a container with a seq, also when both sessions belong to A, because each copy
  goes through the relay and HandoverDedup skips only once. v10.3.5 has the same maxima; keeping content keys (5.3)
  doesn't help.
- **K4. A channel message or an edit delivered by A before Preparing.** A delivers it from its `getDifference` while
  its push is still queued for a session of A; after the switch B gets the push through the continued session, and I5
  delivers it, because B never sent it. HandoverDedup starts in Preparing, after the delivery of A, and the queued bit
  covers only new messages of the common box. `ch1` in 32 final states of `ch1,ch2,m1`, `e1` in 19 of `m1,e1,m2`.
  v10.3.5 drops such a channel push as old (and loses others). The candidate `queued_bit_all`: the always-on queued
  bit for messages of channels and for every version of an edit.

Decisions of the owner (2026-12-20; the order is: no loss, then no duplicate; each is proven in the model before the
code relies on it):
- K4: the always-on queued bit for channel messages and edit versions (`queued_bit_all`, 0 losses and no K4 duplicate
  in the model), with the guard of the server in step 3.
- K2: B returns its session record unseeded (fresh duplicate checkers), so that the next attempt processes the
  re-sends, or an equivalent, which the model shows loss-free; with the failure paths of B and the relay journal in
  step 3, where the model gets a per-session seeding of the record.
- K1: the variant "A stops delivering after the commit and only relays" (P18) is evaluated in the model in step 3 and
  adopted there, if it shows 0 losses and no new duplicate; otherwise the behaviour of v10.3.5 stays, documented.
- K3: the documented residue of report 5.3 (as in v10.3.5), unless the relay-only change removes it.

Step 2 (`#0` at the cut) changes none of them: the model's `#0` is already released at the cut by facts.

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
| `rc2_pause`: `#0` gets no new queries from the pause, and the fact "idle" (no query in flight on `#0`) ends it | td-patch 0003: `SessionMultiProxy::excludes_first_session` in `send`, `resize_sessions`, `close_idle_sessions`, `on_query_finished`; `check_first_session_idle` → `NetQueryDispatcher::on_first_main_session_idle` → `xfirst_main_session_idle`; the server: `Client::restart` sets `xfirst_main_session`, `can_finish_restart_pause` waits for `is_first_session_idle_` | (P10, not in the model: `#0` is one session there) | `TM11-send_to_first`, `TM13-idle_with_queries`, `TM12-reopen_first`: continuation R0 (W11, W25); `TM19-no_resend`: `hot_inflight` of `test/restart/hot_handover_test.py` (offline the unsent queries of `#0` are sent by other sessions only with `Session::resend_pending_queries`); handover-test `test_first_session_calls` (the server's calls) |
| `rc2_cut`: `#0` is released (`released`), and the commit comes only after the record is published | td-patch 0008: `NetQueryDispatcher::release_first_main_session` → `SessionMultiProxy::release_first_session` → `SessionProxy::release_session` → `Session::release`, answered after `hand_over_session`; the server: `Client::on_restart_retired` → `xrelease_first_main_session` → `on_first_session_released` → `save_restart_database` | `orphan0`, `release_not_awaited` | `TM16-released_not_published`, `TM14-release_answered_early`: continuation R0 (W22, the hold point of `handover/0090-test-only-hold-hooks.patch`); handover-test `test_first_session_calls` (the database is saved only after the answer) |
| the records of the table live until they are continued and the continuing Session is closed (no TTL) | td-patch 0008: `HandedOverSessions::erase_expired` (only an expired key, with a line), `hand_over_session` (the record of the closed continuing Session), `add_handed_over_tmp_auth_key_ids` | `record_ttl_expires` | `TM15-record_ttl_expires`, `TM18-entry_dropped_at_continue`: continuation W23, W23b |
| `rc2_cancel`: a cancel gives `#0` back to A, whose new `#0` continues the record; while the release is in flight `#0` isn't opened | the server: `reset_hot_restart_options` resets `xfirst_main_session`; td-patch 0003: `is_first_session_held_`, set by td-patch 0008 until the release is answered | `cancel_without_reset` | `TM17-hold_ignored`: continuation R8 (W8); handover-test `test_first_session_calls` (the reset at a cancel, a refused restart, every start and the second failure of the next instance) |

The release of `#0` needs no relay: in step 2 what `#0` of A received before the cut and didn't process is still
dropped by B's seeded `#0` (as for `#1..#18` since step 1), until the relay of step 3 copies it.

Not in steps 1 and 2: the relay and its markers (`no_relay`, `relay_after_enqueue`, `relay_not_fifo`,
`subscribe_not_atomic`, `no_clean`, step 3), `guard_forgets_other_instance` (HandoverDedup itself, unchanged:
handover-test).
Until step 3 the continued sessions drop the repeats of what the old instance received, but didn't process, because it
was closing (the relay copies them, step 3); all steps go into one release.

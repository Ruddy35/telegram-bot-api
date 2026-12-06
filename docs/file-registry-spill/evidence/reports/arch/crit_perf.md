Critique of the design ("many bots on many cores"), performance lens. Label: critique-performance.
Evidence directory: $SCRATCH/arch/critique-performance/ (called C below). Nothing in /home/user/telegram-bot-api was changed. "(est.)" marks an estimate.

## 0. Verdict

Most of the arithmetic is right. The code references hold, and the disk payoff numbers are right. The research numbers I re-ran reproduce: stock pinned to 1 core gave 64.1-67.6k rps (the research had 63.0k), and stock on 3 unpinned cores gave 40.5-41.8k (the research had 38.8k).

Two new measurements, both run under the bench lock, change the Stage 0/1 plan:

1. **Q and pinning act as substitutes, not as complements.** The design says "pinning is needed" and "one pinned core per shard was best". Both statements come from runs of the stock binary. In those runs the penalty for an unpinned process came mostly from the per-request wake-up of scheduler 2, which Q removes. With Q, one process on 3 unpinned cores is as fast as, or faster than, the same process pinned to 1 core:
   - getChatMember: 83.0k vs 77.6k (1.07x);
   - getMe: 104.2k vs 107.1k (0.97x).
   Stock gives 0.62x and 0.68x. Measured at saturation, Q doubles an unpinned 3-core process (41.1k → 83.0k and 54.6k → 104.2k). When the process is pinned, Q adds only +18% and +33%. The design's "+35-45%" and its estimates of 68-77k (getMe) and 44k (TDLib) are therefore wrong in both directions, depending on the layout.
2. **W (kick the watchdog only when due) makes the tail latency worse at high TDLib-bound load, even when Q is applied.** On aged servers, quick and qonly differ only by W, because L acts only in the first 600 s. In 3 of 3 repeats:
   - at 35k: p99 15.5 / 14.0 / 7.6 ms for quick vs 0.42 / 0.44 / 0.41 ms for qonly;
   - at 30k: 3.39 / 1.09 / 1.10 ms vs 0.76 / 0.33 / 0.32 ms.
   The design's own runs show the same pattern: 38.4 vs 0.58 ms and 6.72 vs 0.84 ms. Meanwhile Q alone raises scheduler 0's cost per TDLib-bound request by 25-59%. So neither "Q first" nor "Q+W" is a clean win as planned.

## 1. New measurements (both under `flock -w 7200 .../arch/bench.lock`)

### M1: Q with and without pinning (C/pinq.py)

Setup:
- Stock build-pr3 binary vs design/bin-qonly.
- 12 offline TDLib instances per server (6 tokens of each of 2 bot ids), aged more than 620 s.
- Closed-loop busy-poll loadgen from arch/multiprocess: 4 connections per token, 48 in total, on CPU 3. This is the same method as multiprocess/aged_scale.py.
- `taskset -a -p` re-pins all threads before each step, to '0' or to '0-2'.
- 2 rounds, 15 s windows with 3 s of warm-up.
- Scheduler CPU comes from tgbotapi_thread_cpu_seconds_total.

Medians of the 2 rounds:

| Request | Cores | Stock | qonly | qonly vs stock |
|---|---|---|---|---|
| getChatMember | 1 | 65.9k rps (15.1 µs/req; s4 10.43, s0 2.26 µs) | 77.6k (12.7 µs; s4 9.64, s0 2.41) | x1.18 |
| getChatMember | 3 | 41.1k (34.8 µs; s4 23.30, s0 5.71) | 83.0k (17.6 µs; s4 11.78, s0 5.08) | x2.02 |
| getMe | 1 | 80.7k (12.3 µs) | 107.1k (9.1 µs) | x1.33 |
| getMe | 3 | 54.6k (21.8 µs) | 104.2k (9.5 µs) | x1.91 |

Notes:
- In the 3-core rows, s4 was at about 0.96-0.98 of a core for both binaries, so these are saturation numbers.
- The busy-poll client always shows about 100% CPU, so its CPU cannot show whether it was a limit. The 3-core qonly getMe result (0.99 server core at 104k) shows that the client can drive at least 107k.

Files: C/pinq.jsonl, C/measure.log, C/pinq_summary.txt. Time: 22:41:06-22:45:56 UTC.

### M2: open-loop repeats, stock vs qonly vs quick (C/bench/run_rep.sh)

Setup:
- Copies of the design's bench2.py and lg.
- 8 bots, aged 647-921 s.
- TDLib-bound mix at 30k and 35k req/s.
- 3 rounds, with the server order rotated each round.
- Server on CPUs 0-2, lg on CPU 3. lg used at most 66% of its core.

Results (median µs per request where shown):

| Rate | Binary | p99 per round (ms) | s4 | s0 | Total |
|---|---|---|---|---|---|
| 30k | stock | 18.4, 51.2, 41.0 | 30.69 | 11.32 | 49.8 |
| 30k | qonly | 0.76, 0.33, 0.32 | 23.95 | 14.18 | 42.5 |
| 30k | quick | 3.39, 1.09, 1.10 | 25.44 | 9.20 | 35.3 |
| 35k | stock | 104, 107, 172 | 27.85 | 7.91 | 42.7 |
| 35k | qonly | 0.42, 0.44, 0.41 | 22.69 | 12.51 | 39.4 |
| 35k | quick | 15.5, 14.0, 7.6 | 23.11 | 7.98 | 32.1 |

Scheduler 0 utilization: stock 26-35%, qonly 42-45%, quick 27-28%.

Files: C/bench/rep.jsonl, C/bench/run_rep.log, C/rep_summary.txt. Time: 22:46:18-22:51:09 UTC.

### Arithmetic re-check (no lock)

`python3 C/recompute.py` → C/recompute.out. It recomputes every derived number of design §1.6, the router per-core figures and the payoff tables from the raw jsonl files.

### Peak RSS

Read from /proc (VmHWM), not a timing measurement, not under the lock. See C/rss_notes.txt.

## 2. Defects

See the structured list. In order:
1. The pinning conclusions were measured without Q.
2. The Q gain is mis-sized (+19 to +52% from the design's own data, ~2x unpinned, +18-33% pinned).
3. W makes p99 worse at high load.
4. Q alone raises scheduler 0's cost.
5. The "before" sustained rates are inconsistent between §0 and §1.2.
6. The HAProxy headline uses router-less scaling numbers.
7. The capacity rule is wrong for 1-core shards.
8. The cost of the wake-up is overstated and also depends on the regime.
9. "1.42 cores max" contradicts the design's own 1.495.
10. The quick-vs-qonly s4 range is understated.
11. The 68-77k estimate is a peak number and is close to the generator's ceiling.
12. latency_ab results are under-reported (exit code 1, an INCONCLUSIVE, +2.5-3.0 MB peak RSS).
13. Emulated disk stalls are labelled "measured".
14. RSS is used instead of PSS for the per-process overhead.
15. The capacity loss of option C is mis-stated.
16. K=3 ran near the load generator's limit.
17. The restart and downtime timings are generalized from tiny shards.
18. "Break-even" is really a 1 GiB policy threshold.
19. Single-run p99 values are used for the "sustained" claims.
20. The spill CPU estimate omits the sweep budget.

## 3. Verified as correct

See the structured list.

## 4. Generator and pinning honesty

- **Design runs.** lg peaked at 82.4% of its core at 60k (qonly getMe). That is 13.7 µs per request, so its ceiling is about 73k (est.). The design's "lower bound" wording is right, but no single-lg number above about 65k is reliable.
- **K=3 in the multiprocess runs.** The fresh K=3 run was limited by the client: the shards were at only 0.81-0.89 of a core, at 140.7k. In the aged K=3 run the shards were at 0.94-0.96, against 0.98 for K=1. So 2.87x is a lower bound.
- **Pinning.** Servers were always on CPUs 0-2 and the generator on CPU 3. K=3 used all 4 vCPUs. That setup is honest. However, every Q figure in the design came from unpinned 3-core runs, and every pinning figure came from the stock binary. M1 shows that the two effects interact strongly.

## 5. Cleanup

- All 5 servers I started were stopped, and their work directories were deleted. No telegram-bot-api process of mine is running.
- C is 196 KB.
- No build was needed. I used the design's existing binaries.
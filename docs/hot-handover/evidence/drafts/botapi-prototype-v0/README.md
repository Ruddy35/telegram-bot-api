# Bot API prototype v0 of the hot handover

Evidence only: the prototype of the first design, built by the research agent `botapi-handover` (see
`../../research/botapi-handover.md`). The TDLib part was stubbed with `td_api::testCallEmpty`, and the prototype
predates the critiques: it has the defects fixed in the final design (`docs/hot-handover/README.md`, section 15).
Stage 3 starts from the final design, not from this diff.

- `hot-handover-prototype.diff`: +228/-26 lines in 6 files of `telegram-bot-api/`, against master at image sha-c77a2a1.
- `hot_test.py`, `hot_test.log`: 10 offline hot handover scenarios with the fake authorization of `test/restart`.
- `cold_regression.log`: the 18 existing restart scenarios of `test/restart/restart_test.py` with the flag off.

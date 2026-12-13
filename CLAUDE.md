# CLAUDE.md

This repository is `Ruddy35/telegram-bot-api`, a fork of `tdlib/telegram-bot-api`: the Telegram Bot API HTTP server
(C++17 on TDLib) with the changes listed in [README.md](README.md), section "Changes of this fork".

## Language

- All new documentation, specifications, instructions, READMEs, code comments, commit messages and pull request
  descriptions are written in English.
- Existing documents in other languages (for example `docs/file-registry-spill/RESUME.md` and
  `handover/RUNBOOK.ru.md`) may stay as they are.
- This rule is about files in the repository; conversations with the owner may be in any language.

## Where things are

| Path | Contents |
|---|---|
| [README.md](README.md), [RESTARTS.md](RESTARTS.md), [METRICS.md](METRICS.md), [VERIFICATION.md](VERIFICATION.md) | user-facing documentation of the fork: options, graceful TDLib restarts, metrics, proofs and checks |
| [td-patches/](td-patches/README.md) | patches of TDLib, applied by CMake at configuration; TDLib sources in `td/` are changed only through them |
| [docs/architecture/](docs/architecture/README.md) | architecture reference of the server for developers |
| [docs/file-registry-spill/](docs/file-registry-spill/README.md) | FileNode RAM spill: specification and evidence, frozen; to resume, see `RESUME.md` |
| [docs/hot-handover/](docs/hot-handover/README.md) | hot handover of a bot between two TDLib instances during restarts (`--tdlib-restart-hot-handover`, implemented in Stage 3; user documentation in RESTARTS.md): design, stages, evidence and the agents' research |
| [handover/](handover/README.md) | test-only TDLib patches of the hot handover, the live test harness, the offline wire test, the runner `run_tests.sh` and the procedure `RUNBOOK.ru.md` |
| `test/` | tests of the fork; `test/run_all.sh <build dir>` runs all of them, including `test/test_docs.py`, which checks that the documentation matches the code, and the offline hot handover tests `test/restart/hot_handover_test.py` and `test/handover/` |

## Conventions

- The name of every option with a quantity ends with its unit: `-seconds`, `-mib`, `-kib` or `-hz`; metrics have units
  in their names too (README.md, "Changes of this fork").
- Claims in specifications carry evidence: a code location (`file:line`), a documentation URL with a quote, a
  measurement with its file, or an explicit estimate.
- Never write bot tokens, `api_hash` or other secrets into the repository, logs or evidence files.

## Development rules

- **Minimal changes, maximal tests.** A change touches as little code as it can (TDLib only through `td-patches/`)
  and comes with as many tests as can check it.
- **Pull requests.**
  - Every change goes through a pull request opened as a draft; the owner reviews and merges it.
  - Every follow-up starts on a new branch from the current `master`.
  - Before pushing to a branch, check that its pull request isn't merged or closed; never push to the branch of a
    merged pull request.
  - Never force-push or rewrite published history.
- **Releases and CI.**
  - Releases are made only by "Run workflow" of `.github/workflows/docker.yml` on `master`. It picks the tag
    `v<project(VERSION) of CMakeLists.txt>.<N>` (`-rc<K>` for a pre-release), publishes the image and creates the
    GitHub Release. Never create, move or delete `v*` tags by hand.
  - `project(VERSION)` in `CMakeLists.txt` and `version_` in `telegram-bot-api/telegram-bot-api.cpp` change only by
    merging upstream; never edit them.
  - CI builds nothing on push or pull requests: build and run `test/run_all.sh` locally. To check a branch's Docker
    build, run the workflow on that branch.
- **Live tests.**
  - Only bots, channels and accounts made for the tests take part; never a production bot (the test tools refuse the
    IDs in `HARNESS_PRODUCTION_BOT_IDS`).
  - Tests may be fully automated, on the owner's computer or on a VPS, including the actions of a person's account.
  - Secrets (bot tokens, `api_hash`, sessions of accounts) stay on the machines that run the tests: they reach the test
    tools from stdin (`handover/run_tests.sh set-secret`) or from the owner, and the tools redact them in their outputs.
- **Evidence.** Results of live runs are committed only after anonymization: IDs of bots, channels and accounts,
  usernames, IP addresses of servers and the name of the home directory are replaced with the placeholders of the
  earlier evidence (table in `docs/hot-handover/evidence/live-2026-12-07/README.md`), and the files are scanned for
  token-like strings before the commit.

# Evidence for the FileNode RAM spill specification

This directory holds the reports and the measurement evidence behind `../README.md` (the specification).
The file-by-file index, with what each file proves, is §14 of the specification.

Nothing here is built by CMake or run by `test/run_all.sh`. The sources are research harnesses; several of them use
`#define private public` or a modified TDLib tree, which the production code must not do (§1.4, D-19).

## Origin

The research ran in a temporary scratch directory, written as `$SCRATCH` in the logs and scripts. It held:

| Scratch path | Content | Here |
|---|---|---|
| `$SCRATCH/src-pr3` | repository at 7afd9d2 with TDLib bc9c263 and td-patches 0001+0002 applied | not kept (rebuild from a clean checkout) |
| `$SCRATCH/build-pr3` | its CMake build (static TDLib libraries used by the harnesses) | not kept |
| `$SCRATCH/spill/results` | spill design, critiques, research reports (Dec 4) | `reports/spill/` |
| `$SCRATCH/arch/results` | multi-core architecture reports, including the disk verdict | `reports/arch/` |
| `$SCRATCH/spill/{feasibility,memory,compression,design,latency}` | research harnesses and runs | `proto/`, `memory/`, `compression/`, `index-bench/`, `latency/` |
| `$SCRATCH/spill/critique-*` | measurements made by the Dec 4 critics | `critique-measurements/` |
| `$SCRATCH/s0-patchgen` | unmerged Stage-0 draft (never applied to the repository) | `stage0-draft/` |
| `$SCRATCH/spillspec/*` | follow-up analyses, spec version 1 review, revision checks | `reports/followup/`, `reports/spec-v1/`, `spillspec-*/` |
| `$SCRATCH/minspill/*` | Stage 3 without index compression: savings harness, minimal codec, production-shaped `revise/revise.diff` (548 lines, not applied anywhere), in-TDLib runs, critic checks | `minimal-stage3/` (cited by `../minimal-stage3.md` §12) |
| `$SESSION/subagents/workflows/*/journal.jsonl`, `$SESSION/workflows/scripts/*.js` | full return value of every agent in the four research runs (evaluate-filenode-spill, multicore-bot-api, spill-readiness, minimal-stage3), and the run scripts | `raw-agent-results/` |
| `$SCRATCH/arch/{design,multithread}/*.diff` | architecture sketches: quick query release, loop, TDLib-groups variant (not part of the spill) | `arch-diffs/` |

Not kept: the 4.7 GB io data set, the compression `.bin` inputs (regenerate them with `compression/gen.cpp`),
binaries and object files.

## Rebuilding a harness

The harnesses link against the static libraries of a TDLib build of the baseline tree. `memory/flags.sh` and
`compression/flags.sh` show the flags; set `SCRATCH` to a directory holding `src-pr3` (a checkout with the patches
applied) and `build-pr3` (its build) first.

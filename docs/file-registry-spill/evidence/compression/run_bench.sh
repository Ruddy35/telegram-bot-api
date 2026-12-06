#!/bin/bash
# Runs all compression benchmarks sequentially on one pinned core. Output: runs/<what>_<dataset>_<order>.md/.err
cd "$(dirname "$0")"
B() { # what dataset order cold
  local out=runs/$1_$2_$3
  echo "start $out $(date +%T)" >> runs/progress.log
  taskset -c 3 ./bench fields_$2.bin tl_rel_$2.bin tl_abs_$2.bin 100000 $1 $3 $4 > $out.md 2> $out.err
  echo "done  $out $(date +%T) rc=$?" >> runs/progress.log
}
B c2 mixed seq 1
B ablate mixed seq 0
B main mixed seq 1
B c2 mixed shuf 1
B c1 mixed shuf 0
B c2 media seq 0
B c2 randid seq 0
B c1 media seq 0
B c1 randid seq 0
B abs mixed seq 0
echo ALLDONE >> runs/progress.log

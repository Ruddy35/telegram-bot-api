#!/bin/bash
# Second pass with bench2 (adds the no-copy in-place row); waits for run_bench.sh to finish.
cd "$(dirname "$0")"
until grep -q ALLDONE runs/progress.log 2>/dev/null; do sleep 10; done
B() {
  local out=runs/b2_$1_$2_$3
  echo "start $out $(date +%T)" >> runs/progress.log
  taskset -c 3 ./bench2 fields_$2.bin tl_rel_$2.bin tl_abs_$2.bin 100000 $1 $3 $4 > $out.md 2> $out.err
  echo "done  $out $(date +%T) rc=$?" >> runs/progress.log
}
B c2 mixed seq 1
B c1 mixed seq 1
echo ALLDONE2 >> runs/progress.log

#!/bin/bash
# Trimmed remainder: waits for the running main benchmark (pid given), then sensitivity runs and the clean C2 pass.
cd "$(dirname "$0")"
while kill -0 "$1" 2>/dev/null; do sleep 5; done
echo "done  runs/main_mixed_seq (orphaned) $(date +%T)" >> runs/progress.log
B() { # binary what dataset order cold
  local out=runs/$1_$2_$3_$4
  [ "$1" = bench ] && out=runs/$2_$3_$4
  echo "start $out $(date +%T)" >> runs/progress.log
  taskset -c 3 ./$1 fields_$3.bin tl_rel_$3.bin tl_abs_$3.bin 100000 $2 $4 $5 > $out.md 2> $out.err
  echo "done  $out $(date +%T) rc=$?" >> runs/progress.log
}
B bench2 c2 mixed seq 1
B bench c2 mixed shuf 0
B bench c2 media seq 0
B bench c2 randid seq 0
B bench ablate media seq 0
B bench ablate randid seq 0
echo ALLDONE3 >> runs/progress.log

#!/bin/bash
# Stage-3-alone emulation matrix (label savings-measured). Sequential, under the bench lock, pinned to CPU 2.
D=evidence/minimal-stage3/savings-measured
L=$SCRATCH/arch/bench.lock
cd $D
run() { local name=$1; shift; flock $L taskset -c 2 ./ss --download=0.30 --upload=0.05 "$@" > runs/$name.txt 2>&1; echo "$name rc=$?"; }
for c in 0.80 0.90 0.95; do
  run stats_random_$c --cold=$c --store=none
  for k in tl var c1lit c1canon const:155 const:95 const:80 const:56 const:43; do
    run malloc_${k/:/}_$c --cold=$c --store=malloc --codec=$k --no-stats
  done
  for k in c2p c2pcanon c1lit tl const:35 const:43 const:49; do
    run block_${k/:/}_$c --cold=$c --store=block --codec=$k --no-stats
  done
  for k in tl c1lit; do run s1a_malloc_${k}_$c --cold=$c --store=malloc --codec=$k --no-stats --s1a; done
  run s1a_block_c2p_$c --cold=$c --store=block --codec=c2p --no-stats --s1a
done
run stats_oldest_0.95 --cold=0.95 --store=none --oldest
run oldest_block_c2p_0.95 --cold=0.95 --store=block --codec=c2p --no-stats --oldest
run oldest_malloc_c1lit_0.95 --cold=0.95 --store=malloc --codec=c1lit --no-stats --oldest
run batchall_block_c2p_0.95 --cold=0.95 --store=block --codec=c2p --no-stats --batch=0
run batchall_malloc_c1lit_0.95 --cold=0.95 --store=malloc --codec=c1lit --no-stats --batch=0
run batch4096_block_c2p_0.95 --cold=0.95 --store=block --codec=c2p --no-stats --batch=4096
run noise_block_c2p_0.95 --cold=0.95 --store=block --codec=c2p --no-stats --noise
run noise_malloc_c1lit_0.95 --cold=0.95 --store=malloc --codec=c1lit --no-stats --noise
run noise_s1a_block_c2p_0.95 --cold=0.95 --store=block --codec=c2p --no-stats --noise --s1a

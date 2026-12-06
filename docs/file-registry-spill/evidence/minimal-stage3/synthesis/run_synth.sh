#!/bin/bash
# label synthesis: rebuild ss2 (savings-measured ss.cpp + codecs tlmin / tlidp / c1idp) and rerun the extra matrix.
W=evidence/minimal-stage3/synthesis
L=$SCRATCH/arch/bench.lock
source $SCRATCH/spill/memory/flags.sh
cd $W && g++ $CXXFLAGS -w -o ss2 ss2.cpp $LIBS && g++ -O2 -o consol2 consol2.cpp || exit 1
mkdir -p runs
run() { local name=$1; shift; flock $L taskset -c 2 ./ss2 --download=0.30 --upload=0.05 "$@" > runs/$name.txt 2>&1; echo "$name rc=$?"; }
run malloc_tl_0.95_sanity --cold=0.95 --store=malloc --codec=tl --no-stats
run malloc_c1lit_0.95_sanity --cold=0.95 --store=malloc --codec=c1lit --no-stats
for k in tlmin tlidp c1idp; do
  for c in 0.80 0.90 0.95; do run malloc_${k}_$c --cold=$c --store=malloc --codec=$k --no-stats; done
  run progressive_malloc_${k}_0.05 --progressive=0.05 --store=malloc --codec=$k --no-stats
done
run s1a_malloc_tlmin_0.95 --cold=0.95 --store=malloc --codec=tlmin --no-stats --s1a
for a in "0" "1024 330" "2048 330" "4096 330" "4096 2000"; do flock $L taskset -c 2 ./consol2 $a; done > consol2_out.txt

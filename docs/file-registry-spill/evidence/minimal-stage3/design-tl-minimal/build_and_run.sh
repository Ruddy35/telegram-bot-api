#!/bin/bash
# Reproduces the design-tl-minimal scratch runs (copies only; src-pr3 and build-pr3 are read-only).
#  1. rt_min: standalone codec proof on real td::FileNode (22 crafted + typical + ineligible + mutation + robustness
#     + 700k-node population with sizes, heap and timings)
#  2. make_patch.py: production-shaped FM.h/FM.cpp copies (overlay/) + minimal.diff; compiled with the TDLib flags
#  3. driver_min: in-TDLib run (overlay-scratch = overlay with the new FileManager state in a side table, because the
#     other objects of the prebuilt libtdcore.a have the old sizeof(FileManager)); SPILL=1 and SPILL=0 must print
#     identical RESULT lines and the same heap after destroying the instance
set -eu
S=$SCRATCH
W=$S/minspill/design-tl-minimal
B=$S/build-pr3
cd $W
source $S/spill/memory/flags.sh
g++ $CXXFLAGS -Wno-conversion -c rt_min.cpp -o rt_min.o && g++ -O3 rt_min.o -o rt_min $LIBS
flock $S/arch/bench.lock taskset -c 2 ./rt_min 700056 > runs/rt_min_700k.txt 2>&1
python3 make_patch.py
g++ -I$W/overlay $CXXFLAGS -c overlay/td/telegram/files/FileManager.cpp -o FileManager_prod.o  # 0 warnings expected
# overlay-scratch is overlay plus the side-table edit (see the SCRATCH ONLY comments in it)
g++ -I$W/overlay-scratch $CXXFLAGS -DCOLD_EPOCH_SECONDS=1 -c overlay-scratch/td/telegram/files/FileManager.cpp -o FileManager.cpp.o
mkdir -p lib && cp $B/td/libtdcore.a lib/libtdcore.a && ar r lib/libtdcore.a FileManager.cpp.o
g++ -I$W/overlay-scratch $CXXFLAGS -w -c driver_min.cpp -o driver_min.o
g++ -O3 driver_min.o -o driver_min ${LIBS//$B\/td\/libtdcore.a/$W\/lib\/libtdcore.a}
for n in 30000 150000; do
  for mode in 1 0; do
    rm -rf db-$mode && mkdir -p db-$mode && $B/restart-test-fake-auth $W/db-$mode/td.binlog 123456 >/dev/null 2>&1
    wait=3.5; [ $n -gt 30000 ] && wait=$([ $mode = 1 ] && echo 60 || echo 12)
    SPILL=$mode WAIT=$wait flock $S/arch/bench.lock taskset -c 2 stdbuf -oL ./driver_min $W/db-$mode $n \
      > runs/driver_spill${mode}_$((n / 1000))k.txt 2>&1
  done
  diff <(grep RESULT runs/driver_spill1_$((n / 1000))k.txt) <(grep RESULT runs/driver_spill0_$((n / 1000))k.txt)
done
rm -rf lib db-0 db-1 driver_min driver_min.o rt_min.o FileManager_prod.o  # large artifacts

#!/bin/bash
# revise: reproduces the final-version evidence (copies only; src-pr3, build-pr3 and other scratch dirs are read-only).
#  1. overlay = design-tl-minimal/overlay + apply_revise.py (critic fixes); Requests.cpp copy gets 7 add_count lines
#  2. compile FileManager.cpp, Requests.cpp and Td.cpp (sizeof(FileManager) changes: Td.cpp allocates it) with the
#     TDLib warning flags (0 warnings expected); revise.diff = production-shaped TDLib change
#  3. driver_rev (production shape in TDLib): SPILL=1 vs SPILL=0 must print identical RESULT lines
#  4. tick (wake-up cost of a 16 s backoff cap), consol3 (fastbin guard freed at once), edge/ (E14 with the type guard)
set -eu
S=$SCRATCH
R=$S/minspill/revise
B=$S/build-pr3
cd $R
source $S/spill/memory/flags.sh
rm -rf overlay && cp -r $S/minspill/design-tl-minimal/overlay overlay && python3 apply_revise.py $R
# (Requests.cpp copy + 7 add_count lines: see revise.diff; recreate it with patch -p0 if needed)
g++ -I$R/overlay $CXXFLAGS -c overlay/td/telegram/files/FileManager.cpp -o FileManager.cpp.o 2> build_prod.log
g++ -I$R/overlay $CXXFLAGS -c overlay/td/telegram/Requests.cpp -o Requests.cpp.o 2> build_requests.log
g++ -I$R/overlay $CXXFLAGS -c $S/src-pr3/td/td/telegram/Td.cpp -o Td.cpp.o 2> build_td.log
mkdir -p lib && cp $B/td/libtdcore.a lib/libtdcore.a && ar r lib/libtdcore.a FileManager.cpp.o Td.cpp.o Requests.cpp.o
g++ -I$R/overlay $CXXFLAGS -w -c driver_rev.cpp -o driver_rev.o
g++ -O3 driver_rev.o -o driver_rev ${LIBS//$B\/td\/libtdcore.a/$R\/lib\/libtdcore.a}
for n in 30000 150000; do
  for mode in 1 0; do
    rm -rf db && mkdir -p db && $B/restart-test-fake-auth $R/db/td.binlog 123456 >/dev/null 2>&1
    wait=3.5; [ $n -gt 30000 ] && wait=$([ $mode = 1 ] && echo 60 || echo 12)
    SPILL=$mode WAIT=$wait flock $S/arch/bench.lock taskset -c 2 stdbuf -oL ./driver_rev $R/db $n \
      > runs/driver_rev_spill${mode}_$((n / 1000))k.txt 2>&1
  done
  diff <(grep RESULT runs/driver_rev_spill1_$((n / 1000))k.txt) <(grep RESULT runs/driver_rev_spill0_$((n / 1000))k.txt)
done
g++ $CXXFLAGS -w tick.cpp -o tick $LIBS
for a in "1 16" "1000 16" "3000 16" "10000 16" "1000 1"; do flock $S/arch/bench.lock taskset -c 2 ./tick $a; done > tick_out.txt
g++ -O3 -std=c++17 consol3.cpp -o consol3
for a in "0 330 0" "4096 330 0" "4096 330 1" "65536 330 1" "4096 2000 1"; do flock $S/arch/bench.lock taskset -c 2 ./consol3 $a; done > consol3_out.txt
(cd edge && g++ $CXXFLAGS -Wno-conversion -w -c edge.cpp -o edge.o && g++ -O3 edge.o -o edge $LIBS && flock $S/arch/bench.lock taskset -c 2 ./edge > edge_out.txt 2>&1)
rm -rf db lib driver_rev driver_rev.o Td.cpp.o Requests.cpp.o FileManager.cpp.o edge/edge.o edge/edge  # large artifacts

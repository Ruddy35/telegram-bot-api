#!/bin/bash
# Rebuilds the Dec 4 spill prototype against the current src-pr3 headers and build-pr3 libraries (copies only) and reruns the 300k driver.
set -u
S=$SCRATCH
W=$S/spillspec/evidence-unknowns/proto
B=$S/build-pr3
cd $W
echo "start $(date -u +%T)"
source $S/spill/memory/flags.sh
CC=$(cat cc_bin.txt)
eval "FLAGS=($(cat cc_flags.txt))"
SECONDS=0; $CC "${FLAGS[@]}" -w -c FileManager_spill.cpp -o FileManager_spill.o || { echo "exit compile-spill-failed"; exit 1; }
echo "compiled spill in $SECONDS s"; g++ $CXXFLAGS -w -c driver.cpp -o driver.o || { echo "exit compile-driver-failed"; exit 1; }
mkdir -p lib && cp $B/td/libtdcore.a lib/libtdcore.a
MEMBER=$(ar t lib/libtdcore.a | grep -x 'FileManager.cpp.o')
echo "member: $MEMBER"
cp FileManager_spill.o FileManager.cpp.o
ar r lib/libtdcore.a FileManager.cpp.o
LIBS_LOCAL=${LIBS//$B\/td\/libtdcore.a/$W\/lib\/libtdcore.a}
echo "compiled driver at $SECONDS s"; g++ -O3 driver.o -o driver $LIBS_LOCAL || { echo "exit link-failed"; exit 1; }
echo "linked at $SECONDS s"; nm -C driver | grep -c 'FileManager_spill_all' 
for backend in ram file; do
  rm -rf db-$backend && mkdir -p db-$backend
  $B/restart-test-fake-auth $W/db-$backend/td.binlog 123456 >/dev/null 2>&1 || { echo "exit fake-auth-failed"; exit 1; }
  echo "=== backend $backend (shuffled restore, page cache dropped)"
  TD_SPILL_BACKEND=$backend TD_SPILL_DIR=$W DRIVER_SHUFFLE=1 TD_SPILL_DROP_CACHE=1 taskset -c 2 ./driver $W/db-$backend 300000
  echo "driver rc=$?"
done
echo "end $(date -u +%T)"
echo "exit 0"

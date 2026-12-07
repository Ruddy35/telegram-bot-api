#!/bin/sh
# Builds elastic-test against the TDLib libraries of handover/prototype (td-patches 0001-0003, unchanged session
# code), which are only read. Output: build-today/elastic-test
set -e
P=<scratch>/handover/prototype/cmake-build/src
B=<scratch>/handover/prototype/cmake-build/src/build
E=<scratch>/handover/elastic
FLAGS="-std=c++17 -fno-omit-frame-pointer -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections -Wall -Wextra -flto-odr-type-merging -Walloc-zero -Wcast-qual -Wconversion -Wdeprecated -Wduplicated-branches -Wduplicated-cond -Wimplicit-fallthrough=2 -Wlogical-op -Wno-psabi -Wno-sign-conversion -Wno-tautological-compare -Wno-unused-parameter -Wnon-virtual-dtor -Wodr -Wpointer-arith -Wsign-compare -Wvla -Wno-maybe-uninitialized -Wno-redundant-move -Wno-stringop-overflow -O3 -DNDEBUG"
INC="-I$P/td -I$P/td/td/generate/auto -I$P/td/tdnet -I$P/td/tdutils -I$B/bot-api/td/tdutils -I$P/td/tdactor -I$P/td/tddb -I$P/td/tde2e"
c++ -D_FILE_OFFSET_BITS=64 -D_GNU_SOURCE $INC $FLAGS -fPIE -o $E/build-today/elastic_test.o -c $E/src/elastic_test.cpp
L=$B/bot-api/td
c++ $FLAGS -Wl,--gc-sections -Wl,--exclude-libs,ALL $E/build-today/elastic_test.o -o $E/build-today/elastic-test \
  $L/libtdclient.a $L/libtdcore.a $L/libtdmtproto.a $L/tddb/libtddb.a $L/tdnet/libtdnet.a $L/tdactor/libtdactor.a \
  $L/tdutils/libtdutils.a $L/sqlite/libtdsqlite.a /usr/lib/x86_64-linux-gnu/libssl.so $L/tde2e/libtde2e.a \
  $L/libtdapi.a $L/tdutils/libtdutils.a /usr/lib/x86_64-linux-gnu/libcrypto.so -ldl /usr/lib/x86_64-linux-gnu/libz.so

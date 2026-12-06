S=$SCRATCH
B=$SCRATCH/build-pr3
CXXFLAGS="-D_FILE_OFFSET_BITS=64 -D_GNU_SOURCE -I$S/src-pr3/td -I$S/src-pr3/td/td/generate/auto -I$S/src-pr3/td/tdnet -I$S/src-pr3/td/tdutils -I$B/td/tdutils -I$S/src-pr3/td/tdactor -I$S/src-pr3/td/tddb -I$S/src-pr3/td/tde2e -std=c++17 -fno-omit-frame-pointer -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-psabi -O3 -DNDEBUG"
LIBS="-Wl,--gc-sections $B/td/libtdcore.a $B/td/tddb/libtddb.a $B/td/tdnet/libtdnet.a $B/td/tdutils/libtdutils.a -lrt -ldl $B/td/sqlite/libtdsqlite.a $B/td/libtdapi.a $B/td/tde2e/libtde2e.a $B/td/libtdmtproto.a $B/td/tdnet/libtdnet.a $B/td/tdactor/libtdactor.a $B/td/tddb/libtddb.a -lssl $B/td/tdutils/libtdutils.a -lcrypto -lz -ldl -lzstd -llz4 -lpthread"

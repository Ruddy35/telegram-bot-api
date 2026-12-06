design-compact-minimal (scratch only; nothing here is part of the repository)
  mcodec.h                 option-1 codec: standalone compact record per FileNode (C2+ grammar minus cross-record refs),
                           public location API only, exact oracle, eligibility; CODEC-BEGIN..END = production part
  mcodec_tdstyle.h         the same, clang-formatted with td/.clang-format (line counting)
  rt_min.cpp               harness: 22 crafted nodes of core-stage3/rt.cpp + 4 extra; gen.cpp population (real FileNode);
                           ablations; fuzz (FUZZ=1); timings (TIMING=1); C2+ size model (C2MODEL=1 [NOIDNAME=1])
  frag.cpp                 glibc heap emulation: per-record malloc vs 4080-B blocks (no reclaim / 50% rewrite), churn days
  consol.cpp               glibc 2.39 fastbin consolidation cost
  skeleton_option1.cpp.txt minimal Stage-3 skeleton (not compiled) for line counting
  build: source ../../spill/memory/flags.sh; g++ $CXXFLAGS -I. -Wno-conversion -c rt_min.cpp && g++ -O3 rt_min.o -o rt_min $LIBS
  run:   ./rt_min ../../spill/compression/fields_mixed.bin 800000

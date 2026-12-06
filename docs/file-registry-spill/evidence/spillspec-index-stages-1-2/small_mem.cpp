#include "fp_index.h"
#include "td/utils/Random.h"
#include <cstdio>
int main() {
  for (size_t n : {10, 100, 1000, 10000, 100000}) {
    spec::FpIndex idx;
    for (size_t i = 0; i < n; i++) idx.insert(spec::Fp96{td::Random::fast_uint32(), td::Random::fast_uint32(), td::Random::fast_uint32()}, static_cast<td::int32>(i + 1));
    std::printf("shards %zu keys %zu: FpIndex %zu B (%.1f B/key); std::map<FullRemote,FileId> today ~%zu B (208 B/key)\n", size_t(1) << FP_SHARD_BITS, n, idx.memory_bytes(), double(idx.memory_bytes()) / n, n * 208);
  }
}

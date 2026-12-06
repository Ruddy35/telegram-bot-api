// Worst single insert of FpIndex: per-insert timing, top values, at 806k and 8M keys.
#include "fp_index.h"
#include "td/utils/Random.h"
#include <time.h>
#include <algorithm>
#include <cstdio>
#include <vector>
static double now_ns() { timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e9 + ts.tv_nsec; }
int main(int argc, char **argv) {
  size_t n = std::strtoull(argv[1], nullptr, 10);
  for (int rep = 0; rep < 3; rep++) {
    spec::FpIndex idx;
    std::vector<double> t(n);
    for (size_t i = 0; i < n; i++) {
      spec::Fp96 f{td::Random::fast_uint32(), td::Random::fast_uint32(), td::Random::fast_uint32()};
      double t0 = now_ns();
      idx.insert(f, static_cast<td::int32>(i + 1));
      t[i] = now_ns() - t0;
    }
    std::sort(t.begin(), t.end());
    std::printf("n=%zu rep %d: p50 %.0f p99 %.0f p99.9 %.0f p99.99 %.0f ns; top5:", n, rep, t[n / 2], t[n * 99 / 100], t[n * 999 / 1000], t[n * 9999 / 10000]);
    for (int k = 1; k <= 5; k++) std::printf(" %.0f", t[n - k]);
    std::printf(" ns; max shard cap %u slots (%u KiB); %.1f B/key\n", idx.max_shard_cap(), idx.max_shard_cap() * 16 / 1024, double(idx.memory_bytes()) / n);
  }
}

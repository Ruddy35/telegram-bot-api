// critic-numbers: cost of M's per-epoch pass over hot nodes (reads last_access_ at offset 460 of each 464-B node),
// with registry-like interleaved allocations; caches evicted before each pass.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <vector>
#include <algorithm>
#include <random>
static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
int main(int argc, char **argv) {
  size_t N = argc > 1 ? atol(argv[1]) : 700000;
  double cold_share = argc > 2 ? atof(argv[2]) : 0.0;  // share of slots that are cold (tagged, not dereferenced)
  std::vector<uintptr_t> slots(N);
  std::vector<void *> resident; resident.reserve(3 * N);
  for (size_t i = 0; i < N; i++) {
    char *n = (char *)malloc(464); memset(n, 0, 464);
    slots[i] = (uintptr_t)n;
    resident.push_back(malloc(30)); resident.push_back(malloc(27)); resident.push_back(malloc(152)); resident.push_back(malloc(30));
  }
  std::mt19937 rng(1);
  for (size_t i = 0; i < N; i++) if (std::uniform_real_distribution<double>(0, 1)(rng) < cold_share) { free((void *)slots[i]); slots[i] = (uintptr_t)malloc(133) | 1; }
  std::vector<char> evict(256 << 20, 1);
  for (int rep = 0; rep < 3; rep++) {
    for (size_t i = 0; i < evict.size(); i += 64) evict[i]++;
    uint32_t epoch = 100 + rep, delay = 360; size_t idle = 0;
    double t = now();
    for (size_t i = 0; i < N; i++) {
      uintptr_t v = slots[i];
      if (v & 1) continue;
      uint32_t *la = (uint32_t *)((char *)v + 460);
      if (*la == 0) *la = epoch; else if (epoch - *la >= delay) idle++;
    }
    double d = now() - t;
    printf("N=%zu cold_share=%.2f pass %.2f ms (%.1f ns/slot), idle %zu\n", N, cold_share, d * 1e3, d / N * 1e9, idle);
  }
}

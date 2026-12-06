// Does malloc_trim(0) called from another thread stall allocations of the main thread (main arena)?
// Heap pattern: per file 160 B (index node) + 32 B (FileIdInfo) + 480 B (FileNode) + 48 + 48 + 32 B, then free the
// node-owned chunks of 95% of files, like the spill experiment.
#include <malloc.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
#include <random>
static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
int main(int argc, char **argv) {
  size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 700000;
  std::vector<void *> keep, node;
  keep.reserve(2 * n);
  node.reserve(4 * n);
  for (size_t i = 0; i < n; i++) {
    keep.push_back(std::malloc(152));
    keep.push_back(std::malloc(24));
    node.push_back(std::malloc(464));
    node.push_back(std::malloc(26));
    node.push_back(std::malloc(28));
    node.push_back(std::malloc(4));
  }
  std::mt19937 rng(1);
  for (size_t i = 0; i < n; i++)
    if (rng() % 100 < 95)
      for (int k = 0; k < 4; k++) std::free(node[4 * i + k]), node[4 * i + k] = nullptr;
  std::atomic<bool> start{false}, done{false};
  double trim_s = 0;
  std::thread t([&] {
    while (!start) {}
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    double a = now();
    malloc_trim(0);
    trim_s = now() - a;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    done = true;
  });
  start = true;
  double max_gap = 0, last = now();
  size_t iters = 0, over1ms = 0;
  std::vector<void *> tmp(64, nullptr);
  while (!done) {
    for (auto &p : tmp) { std::free(p); p = std::malloc(64 + (iters % 7) * 64); }
    double c = now();
    double g = c - last;
    if (g > max_gap) max_gap = g;
    if (g > 1e-3) over1ms++;
    last = c;
    iters++;
  }
  t.join();
  std::printf("n=%zu: malloc_trim(0) in another thread took %.1f ms; main-thread allocation loop: %zu iterations, max gap %.1f ms, gaps > 1 ms: %zu\n",
              n, trim_s * 1e3, iters, max_gap * 1e3, over1ms);
  for (auto p : tmp) std::free(p);
  for (auto p : keep) std::free(p);
  for (auto p : node) std::free(p);
}

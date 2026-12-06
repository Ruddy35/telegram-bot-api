// revise (copy of synthesis/consol2.cpp; adds argv[3]=1: guard freed at once, at the start of each slice):
// synthesis: glibc fastbin build-up during a per-record-malloc spill, and whether a per-slice "guard" allocation
// prevents a later long malloc_consolidate. Allocation sizes follow the reference registry (node 464, fref 30,
// remote_name 27, file_ids 4 B; resident remote-map node 152 + key copy 30 between nodes).
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <algorithm>
static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static void *volatile sink;
int main(int argc, char **argv) {
  size_t N = 700000;
  long guard = argc > 1 ? atol(argv[1]) : 0;      // 0 = no guard; else guard size in bytes
  size_t every = argc > 2 ? atol(argv[2]) : 330;  // spills per slice
  bool immediate = argc > 3 && atoi(argv[3]) == 1;  // malloc + escape + free at the start of a slice, nothing held
  struct Node { void *n, *fref, *name, *ids; };
  std::vector<Node> nodes(N);
  std::vector<void *> resident; resident.reserve(2 * N);
  for (size_t i = 0; i < N; i++) {
    nodes[i] = {malloc(464), malloc(30), malloc(27), malloc(4)};
    memset(nodes[i].n, 1, 464);
    resident.push_back(malloc(152)); resident.push_back(malloc(30));
  }
  std::vector<void *> recs(N);
  void *g = nullptr;
  double gmax = 0, gsum = 0; size_t gcnt = 0;
  double t0 = now();
  for (size_t i = 0; i < N; i++) {
    recs[i] = malloc(133); memset(recs[i], 2, 133);
    // verify: temporary node, decoded and destroyed (served by tcache)
    void *t1 = malloc(464), *t2 = malloc(30), *t3 = malloc(27), *t4 = malloc(4);
    sink = t1; free(t4); free(t3); free(t2); free(sink);
    free(nodes[i].ids); free(nodes[i].name); free(nodes[i].fref); free(nodes[i].n);
    if (guard > 0 && immediate && i % every == 0) {
      double s = now(); void *q = malloc(guard); sink = q; free(q); double d = now() - s;
      gmax = std::max(gmax, d); gsum += d; gcnt++;
    }
    if (guard > 0 && !immediate && i % every == every - 1) {
      double s = now(); free(g); g = malloc(guard); sink = g; double d = now() - s;
      gmax = std::max(gmax, d); gsum += d; gcnt++;
    }
  }
  double spill = now() - t0;
  double s = now(); void *p = malloc(4096); double d = now() - s; sink = p;
  double s2 = now(); void *p2 = malloc(4096); double d2 = now() - s2; sink = p2;
  printf("guard=%ld every=%zu%s: spill %.3f s (%.2f us/node); guard mallocs %zu mean %.1f us max %.1f us; "
         "first later malloc(4096) %.1f us, second %.1f us\n",
         guard, every, immediate ? " immediate" : " held", spill, spill / N * 1e6, gcnt, gcnt ? gsum / gcnt * 1e6 : 0.0, gmax * 1e6, d * 1e6, d2 * 1e6);
  return 0;
}

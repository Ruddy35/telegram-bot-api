// Allocate n FileNode-sized chunks (480 B) plus small companions, free 95% at random,
// then report RSS over time with no further allocation activity (idle) or with light activity.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <random>
#include <unistd.h>
#include <chrono>
#include <thread>
static double rss_mib() {
  FILE *f = fopen("/proc/self/statm", "r"); long a, b; fscanf(f, "%ld %ld", &a, &b); fclose(f);
  return b * 4096.0 / 1048576.0;
}
int main(int argc, char **argv) {
  size_t n = 700000; bool activity = argc > 1 && strcmp(argv[1], "active") == 0;
  std::vector<void *> big(n), s1(n), s2(n);
  for (size_t i = 0; i < n; i++) {
    big[i] = malloc(464); memset(big[i], 1, 464);
    s1[i] = malloc(40); memset(s1[i], 1, 40);   // file_reference_
    s2[i] = malloc(24); memset(s2[i], 1, 24);   // file_ids_
  }
  std::mt19937_64 g(1);
  double r0 = rss_mib();
  for (size_t i = 0; i < n; i++) if (g() % 100 < 95) { free(big[i]); free(s1[i]); free(s2[i]); big[i] = nullptr; }
  printf("before free %.1f MiB, right after free %.1f MiB\n", r0, rss_mib());
  std::vector<void *> keep;
  for (int t = 1; t <= 30; t++) {
    if (activity) { for (int k = 0; k < 2000; k++) { void *p = malloc(64); keep.push_back(p); } }  // ~100 KiB/s of small allocs
    std::this_thread::sleep_for(std::chrono::seconds(1));
    if (t == 1 || t == 5 || t == 10 || t == 12 || t == 15 || t == 20 || t == 30) printf("t=%2ds RSS %.1f MiB\n", t, rss_mib());
  }
}

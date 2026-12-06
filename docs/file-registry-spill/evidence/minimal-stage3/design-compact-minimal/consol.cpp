// When does glibc 2.39 consolidate fastbins? Free K small chunks (interleaved with live 480-B chunks so they cannot
// coalesce on free), then time single mallocs of various sizes.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>
static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
int main(int argc, char **argv) {
  size_t K = argc > 1 ? atol(argv[1]) : 1000000;
  std::vector<void *> small(K), live(K);
  for (size_t i = 0; i < K; i++) { small[i] = malloc(40); live[i] = malloc(464); }
  for (size_t i = 0; i < K; i++) free(small[i]);
  size_t sizes[] = {4096, 1500, 1024, 100000, 464, 64};
  for (size_t s : sizes) {
    double t = now(); void *p = malloc(s); double d = now() - t; static void *volatile sink; sink = p; *(volatile char *)p = 1; free(sink);
    printf("K=%zu freed 48-B chunks: malloc(%zu) took %.1f us\n", K, s, d * 1e6);
  }
  return 0;
}

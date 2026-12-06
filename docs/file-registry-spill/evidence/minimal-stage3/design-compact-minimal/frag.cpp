// glibc heap behaviour of the three storage options (label design-compact-minimal). No TDLib code: the registry is
// emulated by its allocation sizes (memory model default.txt; FileNode 464 B, strings, vector, and the resident
// index allocations of the baseline without Stage 2: remote map node 152 B, key file_reference copy, FileIdInfo 24 B).
//  per-record : one malloc per cold record (option 1), sizes from the measured option-1 chunk histogram
//  blocks     : 4080-B malloc blocks filled with packed records (options 2/3), 69.3 B per record (option 1 bytes)
// Phases: build 700,056 nodes -> spill 95% (665,053) in node order -> 1 "day" of churn (665,053 restores of random
// cold records, each followed by a re-spill of a random hot node) -> 35,000 new nodes. RSS and mallinfo2 after each.
// usage: frag per-record|blocks|blocks-compact|none
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <random>
#include <string>
#include <vector>

static double rss_mib() {
  FILE *f = std::fopen("/proc/self/statm", "r");
  long a = 0, b = 0;
  if (std::fscanf(f, "%ld %ld", &a, &b) != 2) b = 0;
  std::fclose(f);
  return static_cast<double>(b) * 4096.0 / 1048576.0;
}
static double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static std::mt19937_64 rng(42);
static double uni() {
  return static_cast<double>(rng() >> 11) * (1.0 / 9007199254740992.0);
}
static size_t rec_request() {  // option-1 chunk histogram (pop_mixed.txt, default variant); request = chunk - 16
  double x = uni() * 100.0;
  static const double p[] = {18.9, 0.7, 57.2, 9.8, 9.9, 0.7, 0.8, 1.4, 0.4, 0.2};
  static const size_t c[] = {48, 64, 80, 96, 112, 128, 144, 160, 176, 192};
  for (int i = 0; i < 10; i++) {
    if (x < p[i]) return c[i] - 16;
    x -= p[i];
  }
  return 64;
}

struct Node {  // the node and the heap it owns
  void *node = nullptr, *fref = nullptr, *rname = nullptr, *ids = nullptr, *path = nullptr;
};
struct Index {  // resident without Stage 2
  void *map_node, *key_fref, *info;
};
static void make_node(Node &n) {
  n.node = std::malloc(464);
  std::memset(n.node, 1, 464);
  if (uni() < 0.80) n.fref = std::malloc(30);
  if (uni() < 0.70) n.rname = std::malloc(28);
  n.ids = std::malloc(4);
  if (uni() < 0.115) n.path = std::malloc(70);
}
static void free_node(Node &n) {
  std::free(n.node);
  std::free(n.fref);
  std::free(n.rname);
  std::free(n.ids);
  std::free(n.path);
  n = Node();
}

struct Store {  // cold records: per-record malloc or packed 4080-B blocks
  bool blocks = false, compact = false;
  std::vector<void *> rec;             // per-record
  std::vector<char *> block;           // blocks
  std::vector<int> block_live, block_count;
  std::vector<std::vector<uint32_t>> members;  // node ids written into each block (for the rewrite)
  std::vector<int> sparse;                     // blocks with 2 * live < count (rewrite candidates)
  size_t moved = 0;
  std::vector<uint32_t> loc;           // node -> block id (cold)
  int open = -1, open_used = 0;
  size_t block_bytes = 0, live_records = 0;
  static constexpr int PER_BLOCK = 4064 / 70;  // 69.3 B + 2-B offset per record
  void init(size_t n) {
    rec.assign(n, nullptr);
    loc.assign(n, UINT32_MAX);
  }
  void put(size_t id) {
    live_records++;
    if (!blocks) {
      size_t len = rec_request();
      rec[id] = std::malloc(len);
      std::memset(rec[id], 2, len);
      return;
    }
    if (open < 0 || open_used == PER_BLOCK) {
      block.push_back(static_cast<char *>(std::malloc(4080)));
      std::memset(block.back(), 3, 4080);
      block_live.push_back(0);
      block_count.push_back(0);
      members.emplace_back();
      open = static_cast<int>(block.size()) - 1;
      open_used = 0;
      block_bytes += 4080;
    }
    loc[id] = static_cast<uint32_t>(open);
    members[open].push_back(static_cast<uint32_t>(id));
    block_live[open]++;
    block_count[open]++;
    open_used++;
  }
  void take(size_t id) {
    live_records--;
    if (!blocks) {
      std::free(rec[id]);
      rec[id] = nullptr;
      return;
    }
    int b = static_cast<int>(loc[id]);
    loc[id] = UINT32_MAX;
    if (--block_live[b] == 0 && b != open) {
      std::free(block[b]);
      block[b] = nullptr;
      block_bytes -= 4080;
      members[b].clear();
      members[b].shrink_to_fit();
    } else if (compact && b != open && 2 * block_live[b] < block_count[b] && 2 * (block_live[b] + 1) >= block_count[b]) {
      sparse.push_back(b);
    }
  }
  bool cold(size_t id) const {
    return blocks ? loc[id] != UINT32_MAX : rec[id] != nullptr;
  }
  // whole-block rewrite of blocks with live < count / 2 (options 2-with-rewrite and 3)
  void compact_some() {  // called every 64 operations: rewrite every listed sparse block (well inside a 1% budget)
    while (!sparse.empty()) {
      int b = sparse.back();
      sparse.pop_back();
      if (block[b] == nullptr || b == open) continue;
      auto m = std::move(members[b]);
      for (auto id : m) {
        if (loc[id] == static_cast<uint32_t>(b)) {
          block_live[b]--;
          live_records--;
          loc[id] = UINT32_MAX;
          put(id);
          moved++;
        }
      }
      std::free(block[b]);
      block[b] = nullptr;
      block_bytes -= 4080;
    }
  }
};

int main(int argc, char **argv) {
  std::string mode = argc > 1 ? argv[1] : "per-record";
  const size_t N = 700056, COLD = 665053;
  Store st;
  st.blocks = mode != "per-record";
  st.compact = mode == "blocks-compact";
  std::vector<Node> nodes(N);
  std::vector<Index> index(N);
  double r0 = rss_mib();
  for (size_t i = 0; i < N; i++) {  // registration: node and index allocations interleaved, as in register_remote
    make_node(nodes[i]);
    index[i].map_node = std::malloc(152);
    index[i].key_fref = uni() < 0.80 ? std::malloc(30) : nullptr;
    index[i].info = std::malloc(24);
  }
  auto print = [&](const char *phase) {
    auto m = mallinfo2();
    std::printf("%-34s RSS %7.1f MiB | arena %7.1f in use %7.1f free %7.1f MiB | cold %zu",
                phase, rss_mib() - r0, m.arena / 1048576.0, m.uordblks / 1048576.0, m.fordblks / 1048576.0,
                st.live_records);
    if (st.blocks) std::printf(" | blocks %.1f MiB, packed live %.1f MiB", st.block_bytes / 1048576.0,
                               static_cast<double>(st.live_records) * 69.3 / 1048576.0);
    std::printf("\n");
  };
  std::printf("mode %s\n", mode.c_str());
  print("built 700,056 hot nodes");
  if (mode == "none") return 0;
  st.init(N);
  // spill 95% in node order (the pass walks node ids upward); max single-spill time recorded
  std::vector<size_t> ids;
  for (size_t i = 0; i < N; i++) ids.push_back(i);
  std::shuffle(ids.begin(), ids.end(), rng);
  std::vector<char> spill(N, 0);
  for (size_t k = 0; k < COLD; k++) spill[ids[k]] = 1;
  double t0 = now(), worst = 0;
  for (size_t i = 0; i < N; i++) {
    if (!spill[i]) continue;
    double a = now();
    st.put(i);
    free_node(nodes[i]);
    worst = std::max(worst, now() - a);
  }
  std::printf("spill of %zu nodes: %.3f s, worst single spill %.1f us\n", COLD, now() - t0, worst * 1e6);
  print("after spill (95% cold)");
  // one day of churn at R = 7.7/s: 665,053 restores of random cold nodes, each followed by a re-spill of a random
  // hot node (the restored nodes become idle again after T)
  std::vector<size_t> hot, coldv;
  for (size_t i = 0; i < N; i++) (st.cold(i) ? coldv : hot).push_back(i);
  worst = 0;
  double wspill = 0;
  int days = argc > 2 ? std::atoi(argv[2]) : 1;
  for (size_t k = 0; k < COLD * static_cast<size_t>(days); k++) {
    size_t ci = rng() % coldv.size();
    size_t id = coldv[ci];
    double a = now();
    st.take(id);
    make_node(nodes[id]);
    worst = std::max(worst, now() - a);
    coldv[ci] = coldv.back();
    coldv.pop_back();
    hot.push_back(id);
    size_t hi = rng() % hot.size();
    size_t h = hot[hi];
    a = now();
    st.put(h);
    free_node(nodes[h]);
    wspill = std::max(wspill, now() - a);
    hot[hi] = hot.back();
    hot.pop_back();
    coldv.push_back(h);
    if (st.compact && k % 64 == 0) st.compact_some();
    if (k == COLD / 4) print("after 1/4 day of churn");
    if (k % COLD == COLD - 1 && k + 1 < COLD * static_cast<size_t>(days)) {
      char buf[64];
      std::snprintf(buf, sizeof buf, "after %zu days of churn", (k + 1) / COLD);
      print(buf);
    }
  }
  std::printf("churn: worst restore %.1f us, worst re-spill %.1f us\n", worst * 1e6, wspill * 1e6);
  print("after the last day of churn");
  if (st.compact) std::printf("records moved by the rewrite: %zu\n", st.moved);
  // 35,000 new nodes arrive (do they reuse the freed memory?)
  nodes.resize(N + 35000);
  for (size_t i = N; i < N + 35000; i++) {
    make_node(nodes[i]);
    void *a = std::malloc(152), *b = std::malloc(30), *c = std::malloc(24);
    (void)a, (void)b, (void)c;
  }
  print("after 35,000 new nodes");
  t0 = now();
  malloc_trim(0);
  std::printf("malloc_trim(0): %.1f ms\n", (now() - t0) * 1e3);
  print("after malloc_trim");
  // teardown cost (slot destructors on the GC scheduler): cold records vs hot nodes
  t0 = now();
  size_t hot_n = 0, cold_n = 0;
  for (size_t i = 0; i < N; i++) {
    if (nodes[i].node != nullptr) {
      free_node(nodes[i]);
      hot_n++;
    }
  }
  double t_hot = now() - t0;
  t0 = now();
  if (!st.blocks) {
    for (size_t i = 0; i < N; i++) {
      if (st.rec[i] != nullptr) {
        std::free(st.rec[i]);
        cold_n++;
      }
    }
  } else {
    for (auto *b : st.block) {
      if (b != nullptr) {
        std::free(b);
        cold_n++;
      }
    }
  }
  double t_cold = now() - t0;
  std::printf("teardown: %zu hot nodes (node + its heap) in %.1f ms (%.0f ns each); %zu cold %s in %.1f ms\n", hot_n,
              t_hot * 1e3, t_hot * 1e9 / static_cast<double>(hot_n ? hot_n : 1), cold_n,
              st.blocks ? "blocks" : "records", t_cold * 1e3);
  return 0;
}

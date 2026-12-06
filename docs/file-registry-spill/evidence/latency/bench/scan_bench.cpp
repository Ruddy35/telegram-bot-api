// Cost of the metrics proposed for proving the "95% cold" assumption:
//  - sizeof(FileNode) and its tail padding (room for a 4-byte last-access time without growing the object);
//  - cost of a full scan of 700k heap-allocated FileNodes on scheduler 0 (population histogram by idle age);
//  - cost of a sampled scan of 4096 random nodes;
//  - cost of the per-access hook (age bucket increment) in the hot path;
//  - CPU cost of spilling one node on scheduler 0 (FileData serialize + zstd with dictionary).
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <vector>
#include "td/telegram/files/FileData.hpp"
#include "td/telegram/PhotoSizeSource.h"
#define private public
#include "td/telegram/files/FileManager.h"
#undef private

#include "td/utils/common.h"
#include "td/utils/Random.h"
#include "td/utils/tl_helpers.h"

#include <zdict.h>
#include <zstd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <vector>

using namespace td;

static double now_us() {
  return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static int8 read_field(const FileNode *node) {
  return node->download_priority_;
}
static size_t tail_offset() {
  return offsetof(FileNode, ignore_download_limit_) + sizeof(bool);
}

int main(int argc, char **argv) {
  int n = argc > 1 ? std::atoi(argv[1]) : 700056;
  std::printf("sizeof(FileNode)=%zu, end of last member=%zu, tail padding=%zu bytes\n", sizeof(FileNode),
              tail_offset(), sizeof(FileNode) - tail_offset());
  std::printf("sizeof(FullRemoteFileLocation)=%zu sizeof(LocalFileLocation)=%zu sizeof(NewRemoteFileLocation)=%zu\n",
              sizeof(FullRemoteFileLocation), sizeof(LocalFileLocation), sizeof(NewRemoteFileLocation));

  // allocate nodes interleaved with other allocations, like a long-running instance
  std::vector<unique_ptr<FileNode>> nodes(n);
  std::vector<string> noise;
  for (int i = 0; i < n; i++) {
    auto source = PhotoSizeSource::thumbnail(FileType::Photo, 'x');
    FullRemoteFileLocation remote(source, static_cast<int64>(Random::fast_uint64() >> 1), 1, DcId::internal(2),
                                  string(29, 'r'));
    nodes[i] = td::make_unique<FileNode>(LocalFileLocation(), NewRemoteFileLocation(RemoteFileLocation(remote), FileLocationSource::FromServer),
                                         nullptr, 1000, 0, string(), string(), DialogId(), FileEncryptionKey(),
                                         FileId(i + 1, 0), static_cast<int8>(1));
    noise.push_back(string(static_cast<size_t>(Random::fast(16, 600)), 'x'));
  }
  std::vector<int> perm(n);
  for (int i = 0; i < n; i++) {
    perm[i] = i;
  }
  // nodes are visited in file_nodes_ order; shuffle the noise so the heap is fragmented
  std::random_shuffle(noise.begin(), noise.end());
  noise.clear();
  noise.shrink_to_fit();

  for (int rep = 0; rep < 3; rep++) {
    // evict CPU caches between scans
    std::vector<char> evict(64 << 20, 1);
    size_t sink = 0;
    for (size_t i = 0; i < evict.size(); i += 64) {
      sink += static_cast<size_t>(evict[i]);
    }
    double t0 = now_us();
    int64 sum = 0;
    for (int i = 0; i < n; i++) {
      sum += read_field(nodes[i].get());
    }
    double t1 = now_us();
    std::printf("full scan of %d nodes: %.2f ms (%.1f ns/node) sum=%lld sink=%zu\n", n, (t1 - t0) / 1000,
                (t1 - t0) * 1000 / n, static_cast<long long>(sum), sink);
    double t2 = now_us();
    int64 sum2 = 0;
    for (int k = 0; k < 4096; k++) {
      sum2 += read_field(nodes[Random::fast(0, n - 1)].get());
    }
    double t3 = now_us();
    std::printf("sampled scan of 4096 nodes: %.3f ms sum=%lld\n", (t3 - t2) / 1000, static_cast<long long>(sum2));
  }

  // per-access hook: age bucket counter increment
  {
    std::vector<uint32> last_access(n, 0);
    uint64 buckets[8] = {0};
    uint32 coarse_now = 1000000;
    std::vector<int> order(4000000);
    for (auto &x : order) {
      x = Random::fast(0, n - 1);
    }
    double t0 = now_us();
    for (auto i : order) {
      uint32 age = coarse_now - last_access[i];
      int b = age < 60 ? 0 : age < 600 ? 1 : age < 3600 ? 2 : age < 21600 ? 3 : age < 86400 ? 4 : age < 604800 ? 5 : 6;
      buckets[b]++;
      last_access[i] = coarse_now;
      coarse_now += (i & 1);
    }
    double t1 = now_us();
    std::printf("access hook (random node, cache-missing): %.1f ns/access, b0=%llu\n", (t1 - t0) * 1000 / order.size(),
                static_cast<unsigned long long>(buckets[0]));
  }

  // spill-side CPU on scheduler 0: serialize a FileData and compress it with a dictionary
  {
    std::vector<string> raw;
    for (int i = 0; i < 20000; i++) {
      FileData d;
      auto source = PhotoSizeSource::thumbnail(FileType::Photo, 'x');
      string fr(29, '\0');
      for (auto &c : fr) c = static_cast<char>(Random::fast(0, 255));
      d.remote_ = RemoteFileLocation(FullRemoteFileLocation(source, static_cast<int64>(Random::fast_uint64() >> 1),
                                                            static_cast<int64>(Random::fast_uint64()), DcId::internal(2), fr));
      d.size_ = Random::fast(1000, 300000);
      raw.push_back(serialize(d));
    }
    string train;
    std::vector<size_t> sizes;
    for (auto &r : raw) {
      train += r;
      sizes.push_back(r.size());
    }
    string dict(16384, '\0');
    size_t dl = ZDICT_trainFromBuffer(&dict[0], dict.size(), train.data(), sizes.data(), static_cast<unsigned>(raw.size()));
    dict.resize(ZDICT_isError(dl) ? 0 : dl);
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    ZSTD_CDict *cdict = ZSTD_createCDict(dict.data(), dict.size(), 3);
    string out(1024, '\0');
    FileData d;
    d.remote_ = RemoteFileLocation(FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, 'x'), 12345, 678,
                                                          DcId::internal(2), string(29, 'q')));
    d.size_ = 12345;
    double t0 = now_us();
    size_t total = 0;
    for (int i = 0; i < 100000; i++) {
      string s = serialize(d);
      total += ZSTD_compress_usingCDict(cctx, &out[0], out.size(), s.data(), s.size(), cdict);
    }
    double t1 = now_us();
    std::printf("spill CPU: serialize+zstd3+dict per node: %.2f us (mean compressed %zu B)\n", (t1 - t0) / 100000,
                total / 100000);
  }
  return 0;
}

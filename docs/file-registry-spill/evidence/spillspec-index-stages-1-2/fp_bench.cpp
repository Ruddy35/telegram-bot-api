// Memory and latency of the specified FpIndex (SipHash-2-4-128 over the exact compared fields) against
// std::map<FullRemoteFileLocation, FileId>, and of FileIdInfo layouts (unique_ptr chunks vs inline 8 B).
#include "fp_keys.h"

#include "td/telegram/files/FileId.h"
#include "td/telegram/DialogId.h"
#include "td/telegram/UserId.h"
#include "td/utils/Random.h"
#include "td/utils/SliceBuilder.h"
#include "td/utils/WaitFreeVector.h"

#include <malloc.h>
#include <time.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

using namespace td;

static double now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1e9 + ts.tv_nsec;
}
static size_t used() {
  auto m = mallinfo2();
  return m.uordblks + m.hblkhd;
}
struct Lat {
  std::vector<double> v;
  Lat() {
    v.reserve(1 << 21);
  }
  void add(double x) {
    v.push_back(x);
  }
  void print(const char *name) {
    std::sort(v.begin(), v.end());
    double s = 0;
    for (auto x : v) s += x;
    std::printf("  %-28s mean %7.1f ns  p50 %7.1f  p99 %7.1f  p99.9 %8.1f  max %10.1f ns (n=%zu)\n", name, s / v.size(),
                v[v.size() / 2], v[v.size() * 99 / 100], v[v.size() * 999 / 1000], v.back(), v.size());
  }
};

static string rnd_bytes(size_t n) {
  string s(n, '\0');
  Random::secure_bytes(MutableSlice(s));
  return s;
}

// mixed realistic keys: 55% documents/videos/audio, 35% photo sizes (3 per photo id), 5% profile photos, 5% web
static vector<FullRemoteFileLocation> make_keys(size_t n, bool mixed) {
  vector<FullRemoteFileLocation> keys;
  keys.reserve(n);
  static const FileType doc_types[] = {FileType::Document, FileType::Video, FileType::Audio, FileType::Animation,
                                       FileType::Sticker, FileType::VoiceNote};
  static const int32 sizes[] = {'s', 'm', 'x'};
  int64 photo_id = 0;
  for (size_t i = 0; i < n; i++) {
    auto dc = DcId::internal(static_cast<int32>(i % 5 + 1));
    uint32 r = mixed ? Random::fast_uint32() % 100 : 0;
    auto id = static_cast<int64>(Random::secure_uint64());
    auto ah = static_cast<int64>(Random::secure_uint64());
    if (r < 55) {
      keys.emplace_back(mixed ? doc_types[Random::fast_uint32() % 6] : FileType::Document, id, ah, dc, rnd_bytes(29));
    } else if (r < 90) {
      if (i % 3 == 0 || photo_id == 0) photo_id = id;
      keys.emplace_back(PhotoSizeSource::thumbnail(FileType::Photo, sizes[i % 3]), photo_id, ah, dc, rnd_bytes(29));
    } else if (r < 95) {
      keys.emplace_back(PhotoSizeSource::dialog_photo(DialogId(UserId(static_cast<int64>(1 + Random::fast_uint32() % 1000000000))), ah, (i & 1) != 0), id, 0, dc, string());
    } else {
      keys.emplace_back(FileType::Photo, PSTRING() << "https://example.com/images/" << static_cast<uint64>(id) << ".jpg", ah);
    }
  }
  return keys;
}

static void bench_index(const char *title, size_t n, bool mixed) {
  std::printf("== remote keys: %s, n=%zu\n", title, n);
  auto keys = make_keys(n, mixed);
  auto absent = make_keys(200000, mixed);
  std::vector<size_t> order(n);
  for (size_t i = 0; i < n; i++) order[i] = i;
  for (size_t i = n - 1; i > 0; i--) std::swap(order[i], order[Random::fast_uint32() % (i + 1)]);
  spec::FpKey seed{Random::secure_uint64(), Random::secure_uint64()};
  for (int variant = 0; variant < 2; variant++) {
    Lat ins, hit, miss;
    size_t before = used();
    auto *mp = new std::map<FullRemoteFileLocation, FileId>();
    auto *idx = new spec::FpIndex();
    double max_ins = 0;
    for (size_t i = 0; i < n; i++) {
      FileId fid(static_cast<int32>(i + 1), 0);
      double t0 = now_ns();
      if (variant == 0) {
        auto it = mp->lower_bound(keys[i]);  // register_*: find, then insert when absent
        if (it == mp->end() || keys[i] < it->first) {
          mp->emplace_hint(it, keys[i], fid);
        }
      } else {
        auto fp = spec::fp_remote(keys[i], seed);
        if (idx->find(fp) == 0) {
          idx->insert(fp, fid.get());
        }
      }
      double d = now_ns() - t0;
      ins.add(d);
      max_ins = std::max(max_ins, d);
    }
    size_t after = used();
    std::printf(" %s\n", variant == 0 ? "std::map<FullRemoteFileLocation,FileId> (today)" : "FpIndex + SipHash-2-4-128 (spec)");
    std::printf("  memory %.1f MiB = %.1f B/key%s\n", (after - before) / 1048576.0, double(after - before) / n,
                variant == 1 ? "" : " (incl. file_reference_ copies)");
    if (variant == 1) {
      std::printf("  FpIndex::memory_bytes %.1f MiB = %.1f B/key, size %zu, max shard capacity %u slots\n",
                  idx->memory_bytes() / 1048576.0, double(idx->memory_bytes()) / n, idx->size(), idx->max_shard_cap());
    }
    size_t found = 0, false_hits = 0;
    for (size_t j = 0; j < 400000; j++) {
      auto &k = keys[order[j % n]];
      double t0 = now_ns();
      bool r = variant == 0 ? mp->find(k) != mp->end() : idx->find(spec::fp_remote(k, seed)) != 0;
      hit.add(now_ns() - t0);
      found += r;
    }
    for (auto &k : absent) {
      double t0 = now_ns();
      bool r = variant == 0 ? mp->find(k) != mp->end() : idx->find(spec::fp_remote(k, seed)) != 0;
      miss.add(now_ns() - t0);
      false_hits += r;
    }
    ins.print("find+insert");
    hit.print("lookup hit (random order)");
    miss.print("lookup miss");
    std::printf("  found %zu/400000, false hits %zu/%zu\n", found, false_hits, absent.size());
    double t0 = now_ns();
    delete mp;
    delete idx;
    std::printf("  destroy %.2f ms\n", (now_ns() - t0) / 1e6);
  }
}

static void bench_fingerprints() {
  std::printf("== fingerprint cost alone (SipHash-2-4-128 over the canonical fields)\n");
  spec::FpKey seed{Random::secure_uint64(), Random::secure_uint64()};
  FullRemoteFileLocation doc(FileType::Document, 123456789012345, 1, DcId::internal(2), rnd_bytes(29));
  FullRemoteFileLocation photo(PhotoSizeSource::thumbnail(FileType::Photo, 'x'), 123456789012345, 1, DcId::internal(2), rnd_bytes(29));
  FullRemoteFileLocation legacy(PhotoSizeSource::sticker_set_thumbnail(77, 1, 7), 0, 0, DcId::internal(2), "");
  FullRemoteFileLocation web(FileType::Photo, string("https://example.com/images/12345678901234567890.jpg"), 1);
  FullLocalFileLocation local(FileType::Document, "/var/lib/telegram-bot-api/123456789:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA/documents/file_123.pdf", 1700000000123456789ULL);
  FullGenerateFileLocation gen(FileType::Document, "https://example.com/files/report-2026-12.pdf", "#url#");
  auto run = [&](const char *name, auto &&f) {
    const int N = 2000000;
    uint32 sink = 0;
    double t0 = now_ns();
    for (int i = 0; i < N; i++) sink += f().a;
    double t = (now_ns() - t0) / N;
    std::printf("  %-48s %6.1f ns (sink %u)\n", name, t, sink & 1);
  };
  run("document (id, type, dc)", [&] { return spec::fp_remote(doc, seed); });
  run("photo size (id, type, dc, compare type)", [&] { return spec::fp_remote(photo, seed); });
  run("sticker set thumbnail v (id, set id, version)", [&] { return spec::fp_remote(legacy, seed); });
  run("web (url 52 B)", [&] { return spec::fp_remote(web, seed); });
  run("local (path 101 B, mtime, type)", [&] { return spec::fp_local(local, seed); });
  run("generate (#url#, url 44 B)", [&] { return spec::fp_generate(gen, seed); });
}

// FileIdInfo layouts; a 464 B block is allocated per FileId, as FileManager allocates a node per file
struct InfoToday {
  int32 node_id_{0};
  void *file_info_ = nullptr;  // unique_ptr<FileInfo>, always null
  bool pin_flag_{false};
};
struct InfoInline {
  int32 node_id_{0};
  bool pin_flag_{false};
};

static void bench_file_id_info(size_t n) {
  std::printf("== FileIdInfo layouts, %zu FileIds, a 464 B node allocated after each FileId\n", n);
  static_assert(sizeof(InfoToday) == 24, "");
  static_assert(sizeof(InfoInline) == 8, "");
  std::vector<uint32> lookups(4000000);
  for (auto &x : lookups) x = 1 + Random::fast_uint32() % static_cast<uint32>(n - 1);
  for (int variant = 0; variant < 3; variant++) {
    std::vector<void *> nodes;
    nodes.reserve(n);
    size_t before = used();
    WaitFreeVector<unique_ptr<InfoToday>> today;
    WaitFreeVector<InfoInline> wfv_inline;
    spec::ChunkedVector<InfoInline> chunked;
    double t0 = now_ns();
    for (size_t i = 0; i < n; i++) {
      if (variant == 0) {
        today.push_back(make_unique<InfoToday>());
        today[i]->node_id_ = static_cast<int32>(i);
      } else if (variant == 1) {
        wfv_inline.push_back(InfoInline());
        wfv_inline[i].node_id_ = static_cast<int32>(i);
      } else {
        chunked.push_back(InfoInline());
        chunked[i].node_id_ = static_cast<int32>(i);
      }
      nodes.push_back(std::malloc(464));
    }
    double push_ns = (now_ns() - t0) / n;
    size_t after = used();
    size_t node_bytes = 0;
    for (size_t i = 0; i < n; i++) node_bytes += malloc_usable_size(nodes[i]) + 8;
    double t1 = now_ns();
    int64 sink = 0;
    for (auto i : lookups) {
      if (variant == 0) {
        sink += today[i]->node_id_;
      } else if (variant == 1) {
        sink += wfv_inline[i].node_id_;
      } else {
        sink += chunked[i].node_id_;
      }
    }
    double look_ns = (now_ns() - t1) / lookups.size();
    const char *names[] = {"WaitFreeVector<unique_ptr<FileIdInfo>> (today, 24->32 B chunk)",
                           "WaitFreeVector<FileIdInfo> (inline 8 B, not pointer-stable)",
                           "ChunkedVector<FileIdInfo> (inline 8 B, pointer-stable, spec)"};
    std::printf("  %-66s FileIdInfo memory %.1f MiB = %.1f B/id; push+node %.1f ns; random node_id lookup %.1f ns "
                "(sink %lld)\n",
                names[variant], (after - before - node_bytes) / 1048576.0, double(after - before - node_bytes) / n,
                push_ns, look_ns, static_cast<long long>(sink & 1));
    if (variant == 2) {
      std::printf("  ChunkedVector::memory_bytes %.1f MiB\n", chunked.memory_bytes() / 1048576.0);
    }
    for (auto *p : nodes) std::free(p);
  }
}

int main(int argc, char **argv) {
  size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 806063;
  bench_fingerprints();
  bench_file_id_info(715835);
  bench_index("documents only (as idx_bench)", n, false);
  bench_index("mixed (55% common, 35% photo sizes, 5% profile photos, 5% web)", n, true);
  return 0;
}

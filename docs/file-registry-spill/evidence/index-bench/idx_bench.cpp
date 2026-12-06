// Compares FileManager's remote index (std::map<FullRemoteFileLocation, FileId>) with
// (a) the same map with file_reference_ stripped from the key and
// (b) td::WaitFreeHashMap keyed by a 96-bit seeded fingerprint of the compared key fields.
// Memory: mallinfo2 deltas. Latency: per-operation clock_gettime, max = worst single insert (rehash/split stall).
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileId.h"
#include "td/telegram/net/DcId.h"
#include "td/utils/WaitFreeHashMap.h"
#include "td/utils/Random.h"
#include <malloc.h>
#include <time.h>
#include <map>
#include <vector>
#include <algorithm>
#include <cstdio>
#include <cstring>

using namespace td;
static double now_ns() { timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e9 + ts.tv_nsec; }
static size_t used() { auto m = mallinfo2(); return m.uordblks + m.hblkhd; }
static uint64 fmix(uint64 k) { k ^= k >> 33; k *= 0xff51afd7ed558ccdULL; k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ULL; k ^= k >> 33; return k; }

struct Fp96 {
  uint32 a, b, c;
  bool operator==(const Fp96 &o) const { return a == o.a && b == o.b && c == o.c; }
};
struct Fp96Hash { uint32 operator()(const Fp96 &f) const { return f.a; } };

// Sharded open-addressing table: 16-byte slots {fingerprint 96 bits, int32 value}, 256 shards chosen by fp.c,
// position by fast range reduction of fp.a:fp.b, linear probing, grow x1.25 when load > 0.8.
class FpIndex {
  struct Slot { uint32 a, b, c; int32 v; };
  struct Shard { Slot *slots = nullptr; uint32 cap = 0, used = 0; };
  Shard shards_[256];
  static uint32 pos(const Fp96 &f, uint32 cap) { uint64 h = (static_cast<uint64>(f.b) << 32) | f.a; return static_cast<uint32>((static_cast<unsigned __int128>(h) * cap) >> 64); }
  static void put(Shard &s, const Fp96 &f, int32 v) {
    uint32 i = pos(f, s.cap);
    while (s.slots[i].v != 0) { if (s.slots[i].a == f.a && s.slots[i].b == f.b && s.slots[i].c == f.c) { s.slots[i].v = v; return; } if (++i == s.cap) i = 0; }
    s.slots[i] = Slot{f.a, f.b, f.c, v}; s.used++;
  }
 public:
  size_t bytes() const { size_t r = 0; for (auto &s : shards_) r += s.cap * sizeof(Slot); return r; }
  void set(const Fp96 &f, int32 v) {
    Shard &s = shards_[f.c & 255];
    if ((s.used + 1) * 5 > s.cap * 4) {
      uint32 ncap = s.cap < 16 ? 16 : s.cap + s.cap / 4;
      Shard n; n.cap = ncap; n.slots = static_cast<Slot *>(calloc(ncap, sizeof(Slot)));
      for (uint32 i = 0; i < s.cap; i++) if (s.slots[i].v != 0) put(n, Fp96{s.slots[i].a, s.slots[i].b, s.slots[i].c}, s.slots[i].v);
      free(s.slots); s = n;
    }
    put(s, f, v);
  }
  int32 get(const Fp96 &f) const {
    const Shard &s = shards_[f.c & 255];
    if (s.cap == 0) return 0;
    uint32 i = pos(f, s.cap);
    while (s.slots[i].v != 0) { if (s.slots[i].a == f.a && s.slots[i].b == f.b && s.slots[i].c == f.c) return s.slots[i].v; if (++i == s.cap) i = 0; }
    return 0;
  }
};

static uint64 seed1, seed2;
// fields compared by FullRemoteFileLocation::operator== for a common (document) location: id, file_type, dc_id
static Fp96 fingerprint(const FullRemoteFileLocation &l) {
  uint64 id = static_cast<uint64>(l.get_id());
  uint64 t = (static_cast<uint64>(l.file_type_) << 32) | static_cast<uint32>(l.get_dc_id().get_raw_id());
  uint64 h1 = fmix(id ^ seed1) ^ fmix(t + seed1 * 31);
  uint64 h2 = fmix(id ^ seed2) ^ fmix(t + seed2 * 37);
  return Fp96{static_cast<uint32>(h1), static_cast<uint32>(h1 >> 32), static_cast<uint32>(h2)};
}

struct Lat { std::vector<double> v; Lat() { v.reserve(1 << 20); } void add(double x) { v.push_back(x); }
  void print(const char *name) { std::sort(v.begin(), v.end()); double s = 0; for (auto x : v) s += x;
    std::printf("  %-34s mean %7.1f ns  p50 %7.1f  p99 %7.1f  p99.9 %8.1f  max %10.1f ns (n=%zu)\n", name, s / v.size(), v[v.size()/2], v[v.size()*99/100], v[v.size()*999/1000], v.back(), v.size()); } };

int main(int argc, char **argv) {
  size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 806063;
  seed1 = Random::secure_uint64(); seed2 = Random::secure_uint64();
  std::vector<FullRemoteFileLocation> keys;
  keys.reserve(n);
  for (size_t i = 0; i < n; i++) {
    string fref(29, '\0');
    Random::secure_bytes(MutableSlice(fref));
    keys.emplace_back(FileType::Document, static_cast<int64>(Random::secure_uint64()), static_cast<int64>(Random::secure_uint64()),
                      DcId::internal(static_cast<int32>(i % 5 + 1)), std::move(fref));
  }
  std::vector<FullRemoteFileLocation> absent;
  for (size_t i = 0; i < 200000; i++) {
    absent.emplace_back(FileType::Document, static_cast<int64>(Random::secure_uint64()), 0, DcId::internal(2), string());
  }
  std::vector<size_t> order(n); for (size_t i = 0; i < n; i++) order[i] = i;
  for (size_t i = n - 1; i > 0; i--) std::swap(order[i], order[Random::fast_uint32() % (i + 1)]);
  std::printf("keys: %zu document locations, file_reference 29 B\n", n);

  for (int variant = 0; variant < 5; variant++) {
    const char *names[] = {"std::map<FullRemote,FileId> (as today)", "std::map, file_reference_ stripped", "WaitFreeHashMap<Fp96,FileId>", "WaitFreeHashMap<Fp96,int32>", "custom FpIndex (16 B slots)"};
    std::printf("== %s\n", names[variant]);
    Lat ins, hit, miss;
    size_t before = used();
    std::map<FullRemoteFileLocation, FileId> mp;
    WaitFreeHashMap<Fp96, FileId, Fp96Hash> wf;
    WaitFreeHashMap<Fp96, int32, Fp96Hash> wf32;
    auto *fpi = new FpIndex();
    for (size_t i = 0; i < n; i++) {
      FileId fid(static_cast<int32>(i + 1), 0);
      double t0 = now_ns();
      if (variant == 0) {
        mp[keys[i]] = fid;
      } else if (variant == 1) {
        const auto &o = keys[i];
        mp[FullRemoteFileLocation(o.file_type_, o.get_id(), o.get_access_hash(), o.get_dc_id(), string())] = fid;
      } else if (variant == 2) {
        wf.set(fingerprint(keys[i]), fid);
      } else if (variant == 3) {
        wf32.set(fingerprint(keys[i]), static_cast<int32>(i + 1));
      } else {
        fpi->set(fingerprint(keys[i]), static_cast<int32>(i + 1));
      }
      ins.add(now_ns() - t0);
    }
    size_t after = used();
    std::printf("  memory %.1f MiB = %.1f B/key%s\n", (after - before) / 1048576.0, double(after - before) / n, variant == 4 ? " (slot arrays only: see next line)" : "");
    if (variant == 4) std::printf("  FpIndex slot bytes %.1f MiB = %.1f B/key\n", fpi->bytes() / 1048576.0, double(fpi->bytes()) / n);
    size_t found = 0, false_hits = 0;
    for (size_t j = 0; j < 300000; j++) {
      auto &k = keys[order[j % n]];
      double t0 = now_ns();
      bool r = variant < 2 ? mp[k].is_valid() : variant == 2 ? wf.get(fingerprint(k)).is_valid() : variant == 3 ? wf32.get(fingerprint(k)) != 0 : fpi->get(fingerprint(k)) != 0;
      hit.add(now_ns() - t0);
      found += r;
    }
    for (auto &k : absent) {
      double t0 = now_ns();
      bool r;
      if (variant < 2) { r = mp.count(k) != 0; } else if (variant == 2) { r = wf.get(fingerprint(k)).is_valid(); } else if (variant == 3) { r = wf32.get(fingerprint(k)) != 0; } else { r = fpi->get(fingerprint(k)) != 0; }
      miss.add(now_ns() - t0);
      false_hits += r;
    }
    ins.print("insert"); hit.print("lookup hit (random order)"); miss.print("lookup miss");
    std::printf("  found %zu/300000, false hits %zu/%zu\n", found, false_hits, absent.size());
  }
  return 0;
}

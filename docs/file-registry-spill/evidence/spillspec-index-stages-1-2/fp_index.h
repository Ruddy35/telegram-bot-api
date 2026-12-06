// Prototype of the Stage-2 location index (FpIndex) and of the canonical key encodings.
// Experiment only; it is the code the specification describes, compiled against the build-pr3 TDLib headers.
#pragma once

#include "td/utils/bits.h"
#include "td/utils/common.h"
#include "td/utils/logging.h"
#include "td/utils/Slice.h"

#include <cstdlib>
#include <cstring>
#include <utility>

namespace spec {
using td::int32;
using td::int64;
using td::uint32;
using td::uint64;
using td::uint8;

// SipHash-2-4 with 128-bit output, streaming. Keyed PRF: no seed-independent collisions are known.
class SipHasher128 {
  uint64 v0_, v1_, v2_, v3_;
  uint64 tail_ = 0;
  size_t total_ = 0;

  static uint64 rotl(uint64 x, int b) {
    return (x << b) | (x >> (64 - b));
  }
  void round() {
    v0_ += v1_; v1_ = rotl(v1_, 13); v1_ ^= v0_; v0_ = rotl(v0_, 32);
    v2_ += v3_; v3_ = rotl(v3_, 16); v3_ ^= v2_;
    v0_ += v3_; v3_ = rotl(v3_, 21); v3_ ^= v0_;
    v2_ += v1_; v1_ = rotl(v1_, 17); v1_ ^= v2_; v2_ = rotl(v2_, 32);
  }
  void block(uint64 m) {
    v3_ ^= m; round(); round(); v0_ ^= m;
  }

 public:
  SipHasher128(uint64 k0, uint64 k1, bool out128 = true) {
    v0_ = 0x736f6d6570736575ULL ^ k0;
    v1_ = 0x646f72616e646f6dULL ^ k1;
    v2_ = 0x6c7967656e657261ULL ^ k0;
    v3_ = 0x7465646279746573ULL ^ k1;
    if (out128) {
      v1_ ^= 0xee;
    }
  }
  void add_bytes(const char *p, size_t n) {
    while (n > 0) {
      size_t used = total_ & 7;
      if (used == 0 && n >= 8) {
        uint64 m;
        std::memcpy(&m, p, 8);  // little-endian hosts only in this prototype
        block(m);
        p += 8; n -= 8; total_ += 8;
        continue;
      }
      tail_ |= static_cast<uint64>(static_cast<uint8>(*p)) << (8 * used);
      p++; n--; total_++;
      if ((total_ & 7) == 0) {
        block(tail_);
        tail_ = 0;
      }
    }
  }
  void add_u8(uint8 x) { add_bytes(reinterpret_cast<const char *>(&x), 1); }
  void add_u32(uint32 x) { add_bytes(reinterpret_cast<const char *>(&x), 4); }
  void add_u64(uint64 x) { add_bytes(reinterpret_cast<const char *>(&x), 8); }
  void add_str(td::Slice s) {  // length-prefixed, so concatenations stay injective
    add_u32(static_cast<uint32>(s.size()));
    add_bytes(s.data(), s.size());
  }
  uint64 finish64() {
    uint64 b = (static_cast<uint64>(total_) << 56) | tail_;
    block(b);
    v2_ ^= 0xff;
    round(); round(); round(); round();
    return v0_ ^ v1_ ^ v2_ ^ v3_;
  }
  void finish128(uint64 &lo, uint64 &hi) {
    uint64 b = (static_cast<uint64>(total_) << 56) | tail_;
    block(b);
    v2_ ^= 0xee;
    round(); round(); round(); round();
    lo = v0_ ^ v1_ ^ v2_ ^ v3_;
    v1_ ^= 0xdd;
    round(); round(); round(); round();
    hi = v0_ ^ v1_ ^ v2_ ^ v3_;
  }
};

struct Fp96 {
  uint32 a, b, c;
  bool operator==(const Fp96 &o) const {
    return a == o.a && b == o.b && c == o.c;
  }
};

inline Fp96 to_fp96(uint64 lo, uint64 hi) {
  return Fp96{static_cast<uint32>(lo), static_cast<uint32>(lo >> 32), static_cast<uint32>(hi)};
}

// Open-addressing table of {96-bit fingerprint, int32 value}; value 0 marks an empty slot (FileId 0 is invalid).
// 256 shards chosen by the top byte of c; growth is per shard, so one insert rehashes at most one shard.
// No erase: FileManager never erases from its location maps.
class FpIndex {
  struct Slot {
    uint32 a, b, c;
    int32 v;
  };
  struct Shard {
    Slot *slots = nullptr;
    uint32 cap = 0;
    uint32 used = 0;
  };
#ifndef FP_SHARD_BITS
#define FP_SHARD_BITS 8
#endif
  static constexpr size_t SHARD_BITS = FP_SHARD_BITS;
  static constexpr size_t SHARD_COUNT = size_t(1) << SHARD_BITS;
  Shard *shards_ = nullptr;  // allocated on the first insert
  size_t size_ = 0;

  static uint32 pos(const Fp96 &f, uint32 cap) {
    uint64 h = (static_cast<uint64>(f.b) << 32) | f.a;
    return static_cast<uint32>((static_cast<unsigned __int128>(h) * cap) >> 64);
  }
  static Shard &shard_of(Shard *shards, const Fp96 &f) {
    return shards[f.c >> (32 - SHARD_BITS)];
  }
  static Slot *probe(const Shard &s, const Fp96 &f) {  // the slot with f, or the empty slot where f would go
    uint32 i = pos(f, s.cap);
    while (true) {
      Slot &slot = s.slots[i];
      if (slot.v == 0 || (slot.a == f.a && slot.b == f.b && slot.c == f.c)) {
        return &slot;
      }
      if (++i == s.cap) {
        i = 0;
      }
    }
  }
  static void grow(Shard &s) {
    uint32 new_cap = s.cap < 16 ? (s.cap == 0 ? 4 : s.cap * 2) : s.cap + s.cap / 4;
    Shard n;
    n.cap = new_cap;
    n.slots = static_cast<Slot *>(std::calloc(new_cap, sizeof(Slot)));
    CHECK(n.slots != nullptr);
    for (uint32 i = 0; i < s.cap; i++) {
      const Slot &old = s.slots[i];
      if (old.v != 0) {
        *probe(n, Fp96{old.a, old.b, old.c}) = old;
      }
    }
    n.used = s.used;
    std::free(s.slots);
    s = n;
  }
  void clear() {
    if (shards_ != nullptr) {
      for (size_t i = 0; i < SHARD_COUNT; i++) {
        std::free(shards_[i].slots);
      }
      delete[] shards_;
      shards_ = nullptr;
    }
    size_ = 0;
  }

 public:
  FpIndex() = default;
  FpIndex(const FpIndex &) = delete;
  FpIndex &operator=(const FpIndex &) = delete;
  FpIndex(FpIndex &&other) noexcept : shards_(other.shards_), size_(other.size_) {
    other.shards_ = nullptr;
    other.size_ = 0;
  }
  FpIndex &operator=(FpIndex &&other) noexcept {
    if (this != &other) {
      clear();
      shards_ = std::exchange(other.shards_, nullptr);
      size_ = std::exchange(other.size_, 0);
    }
    return *this;
  }
  ~FpIndex() {
    clear();
  }

  int32 find(const Fp96 &f) const {
    if (shards_ == nullptr) {
      return 0;
    }
    const Shard &s = shard_of(shards_, f);
    if (s.cap == 0) {
      return 0;
    }
    return probe(s, f)->v;
  }

  // the key must be absent
  void insert(const Fp96 &f, int32 v) {
    CHECK(v != 0);
    if (shards_ == nullptr) {
      shards_ = new Shard[SHARD_COUNT];
    }
    Shard &s = shard_of(shards_, f);
    if ((s.used + 1) * 5 > s.cap * 4) {
      grow(s);
    }
    Slot *slot = probe(s, f);
    CHECK(slot->v == 0);
    *slot = Slot{f.a, f.b, f.c, v};
    s.used++;
    size_++;
  }

  // the key must be present; replaces its value
  void assign(const Fp96 &f, int32 v) {
    CHECK(v != 0);
    CHECK(shards_ != nullptr);
    Shard &s = shard_of(shards_, f);
    CHECK(s.cap != 0);
    Slot *slot = probe(s, f);
    CHECK(slot->v != 0);
    slot->v = v;
  }

  size_t size() const {
    return size_;
  }
  bool empty() const {
    return size_ == 0;
  }
  size_t memory_bytes() const {
    if (shards_ == nullptr) {
      return 0;
    }
    size_t r = SHARD_COUNT * sizeof(Shard);
    for (size_t i = 0; i < SHARD_COUNT; i++) {
      r += shards_[i].cap * sizeof(Slot);
    }
    return r;
  }
  uint32 max_shard_cap() const {
    uint32 r = 0;
    for (size_t i = 0; shards_ != nullptr && i < SHARD_COUNT; i++) {
      r = r < shards_[i].cap ? shards_[i].cap : r;
    }
    return r;
  }
};

// Pointer-stable chunked array: chunks of 64, 128, ..., 32768 elements, then 32768 each; a chunk is allocated at its
// full size and never moves, so T* stays valid across push_back.
template <class T>
class ChunkedVector {
  static constexpr size_t FIRST_SHIFT = 6;
  static constexpr size_t GEOMETRIC_CHUNKS = 10;                                          // 64 .. 32768
  static constexpr size_t GEOMETRIC_END = ((size_t(1) << GEOMETRIC_CHUNKS) - 1) << FIRST_SHIFT;  // 65472
  static constexpr size_t LAST_SHIFT = FIRST_SHIFT + GEOMETRIC_CHUNKS - 1;                // 15

  td::vector<T *> chunks_;
  size_t size_ = 0;

  static void locate(size_t i, size_t &chunk, size_t &offset) {
    if (i < GEOMETRIC_END) {
      size_t j = (i >> FIRST_SHIFT) + 1;
      size_t k = 63 - static_cast<size_t>(td::count_leading_zeroes64(j));
      chunk = k;
      offset = i - (((size_t(1) << k) - 1) << FIRST_SHIFT);
    } else {
      i -= GEOMETRIC_END;
      chunk = GEOMETRIC_CHUNKS + (i >> LAST_SHIFT);
      offset = i & ((size_t(1) << LAST_SHIFT) - 1);
    }
  }
  static size_t chunk_capacity(size_t chunk) {
    return size_t(1) << (chunk < GEOMETRIC_CHUNKS ? FIRST_SHIFT + chunk : LAST_SHIFT);
  }

 public:
  ChunkedVector() = default;
  ChunkedVector(const ChunkedVector &) = delete;
  ChunkedVector &operator=(const ChunkedVector &) = delete;
  ChunkedVector(ChunkedVector &&other) noexcept : chunks_(std::move(other.chunks_)), size_(other.size_) {
    other.chunks_.clear();
    other.size_ = 0;
  }
  ~ChunkedVector() {
    for (auto *c : chunks_) {
      delete[] c;
    }
  }
  void push_back(const T &value) {
    size_t chunk, offset;
    locate(size_, chunk, offset);
    if (chunk == chunks_.size()) {
      chunks_.push_back(new T[chunk_capacity(chunk)]());
    }
    chunks_[chunk][offset] = value;
    size_++;
  }
  T &operator[](size_t i) {
    size_t chunk, offset;
    locate(i, chunk, offset);
    return chunks_[chunk][offset];
  }
  const T &operator[](size_t i) const {
    size_t chunk, offset;
    locate(i, chunk, offset);
    return chunks_[chunk][offset];
  }
  size_t size() const {
    return size_;
  }
  bool empty() const {
    return size_ == 0;
  }
  size_t memory_bytes() const {
    size_t r = chunks_.capacity() * sizeof(T *);
    for (size_t k = 0; k < chunks_.size(); k++) {
      r += chunk_capacity(k) * sizeof(T);
    }
    return r;
  }
};

}  // namespace spec

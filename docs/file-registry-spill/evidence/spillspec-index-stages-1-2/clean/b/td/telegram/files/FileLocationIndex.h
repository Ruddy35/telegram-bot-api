//
// Copyright Aliaksei Levin (levlam@telegram.org), Arseny Smirnov (arseny30@gmail.com) 2014-2026
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
#pragma once

#include "td/telegram/files/FileId.h"

#include "td/utils/bits.h"
#include "td/utils/common.h"
#include "td/utils/logging.h"
#include "td/utils/Slice.h"

#include <cstdlib>
#include <cstring>
#include <utility>

namespace td {

// SipHash-2-4 with a 128-bit result; a keyed pseudorandom function, so fingerprints of attacker-chosen paths and URLs
// collide only by chance
class FileLocationHasher {
  uint64 v0_;
  uint64 v1_;
  uint64 v2_;
  uint64 v3_;
  uint64 tail_ = 0;
  uint64 total_size_ = 0;

  static uint64 rotl(uint64 x, int b) {
    return (x << b) | (x >> (64 - b));
  }

  void round() {
    v0_ += v1_;
    v1_ = rotl(v1_, 13);
    v1_ ^= v0_;
    v0_ = rotl(v0_, 32);
    v2_ += v3_;
    v3_ = rotl(v3_, 16);
    v3_ ^= v2_;
    v0_ += v3_;
    v3_ = rotl(v3_, 21);
    v3_ ^= v0_;
    v2_ += v1_;
    v1_ = rotl(v1_, 17);
    v1_ ^= v2_;
    v2_ = rotl(v2_, 32);
  }

  void add_block(uint64 m) {
    v3_ ^= m;
    round();
    round();
    v0_ ^= m;
  }

  void add_byte(uint8 c) {
    tail_ |= static_cast<uint64>(c) << (8 * (total_size_ & 7));
    total_size_++;
    if ((total_size_ & 7) == 0) {
      add_block(tail_);
      tail_ = 0;
    }
  }

 public:
  FileLocationHasher(uint64 key0, uint64 key1)
      : v0_(0x736f6d6570736575ULL ^ key0)
      , v1_(0x646f72616e646f6dULL ^ key1 ^ 0xee)
      , v2_(0x6c7967656e657261ULL ^ key0)
      , v3_(0x7465646279746573ULL ^ key1) {
  }

  void add_bytes(Slice data) {
    for (auto c : data) {
      add_byte(static_cast<uint8>(c));
    }
  }

  void add_int(int32 x) {
    auto u = static_cast<uint32>(x);
    for (int i = 0; i < 4; i++) {
      add_byte(static_cast<uint8>(u >> (8 * i)));
    }
  }

  void add_long(int64 x) {
    auto u = static_cast<uint64>(x);
    for (int i = 0; i < 8; i++) {
      add_byte(static_cast<uint8>(u >> (8 * i)));
    }
  }

  // the length is hashed first, so several strings in a row are hashed unambiguously
  void add_string(Slice str) {
    add_int(static_cast<int32>(str.size()));
    add_bytes(str);
  }

  void finish(uint64 &low, uint64 &high) {
    add_block((total_size_ << 56) | tail_);
    v2_ ^= 0xee;
    round();
    round();
    round();
    round();
    low = v0_ ^ v1_ ^ v2_ ^ v3_;
    v1_ ^= 0xdd;
    round();
    round();
    round();
    round();
    high = v0_ ^ v1_ ^ v2_ ^ v3_;
  }
};

// maps 96-bit fingerprints of file locations to file identifiers; replaces std::map<Location, FileId> with the same
// semantics, if equal fingerprints are produced exactly for locations, which are equal by operator==
// FileManager never erases locations, so there is no erase; no method returns a reference into the table
class FileLocationIndex {
 public:
  struct Key {
    uint32 a = 0;
    uint32 b = 0;
    uint32 c = 0;
  };

  struct Seed {
    uint64 key0 = 0;
    uint64 key1 = 0;
  };

  template <class LocationT>
  static Key get_key(const LocationT &location, const Seed &seed) {
    FileLocationHasher hasher(seed.key0, seed.key1);
    hash_location_key(location, hasher);
    uint64 low;
    uint64 high;
    hasher.finish(low, high);
    return Key{static_cast<uint32>(low), static_cast<uint32>(low >> 32), static_cast<uint32>(high)};
  }

  FileLocationIndex() = default;
  FileLocationIndex(const FileLocationIndex &) = delete;
  FileLocationIndex &operator=(const FileLocationIndex &) = delete;
  FileLocationIndex(FileLocationIndex &&other) noexcept
      : shards_(std::exchange(other.shards_, nullptr)), size_(std::exchange(other.size_, 0)) {
  }
  FileLocationIndex &operator=(FileLocationIndex &&other) noexcept {
    if (this != &other) {
      clear();
      shards_ = std::exchange(other.shards_, nullptr);
      size_ = std::exchange(other.size_, 0);
    }
    return *this;
  }
  ~FileLocationIndex() {
    clear();
  }

  // returns an empty FileId if there is no such key
  FileId find(const Key &key) const {
    if (shards_ == nullptr) {
      return FileId();
    }
    const auto &shard = get_shard(shards_, key);
    if (shard.capacity == 0) {
      return FileId();
    }
    return FileId(find_slot(shard, key)->file_id, 0);
  }

  // the key must be absent
  void insert(const Key &key, FileId file_id) {
    CHECK(file_id.is_valid());
    CHECK(file_id.get_remote() == 0);
    if (shards_ == nullptr) {
      shards_ = new Shard[SHARD_COUNT];
    }
    auto &shard = get_shard(shards_, key);
    if ((static_cast<uint64>(shard.size) + 1) * 5 > static_cast<uint64>(shard.capacity) * 4) {
      grow(shard);
    }
    auto *slot = find_slot(shard, key);
    CHECK(slot->file_id == 0);
    *slot = Slot{key.a, key.b, key.c, file_id.get()};
    shard.size++;
    size_++;
  }

  // the key must be present
  void assign(const Key &key, FileId file_id) {
    CHECK(file_id.is_valid());
    CHECK(file_id.get_remote() == 0);
    CHECK(shards_ != nullptr);
    auto &shard = get_shard(shards_, key);
    CHECK(shard.capacity != 0);
    auto *slot = find_slot(shard, key);
    CHECK(slot->file_id != 0);
    slot->file_id = file_id.get();
  }

  size_t size() const {
    return size_;
  }

  bool empty() const {
    return size_ == 0;
  }

  size_t get_memory_size() const {
    if (shards_ == nullptr) {
      return 0;
    }
    size_t result = SHARD_COUNT * sizeof(Shard);
    for (size_t i = 0; i < SHARD_COUNT; i++) {
      result += static_cast<size_t>(shards_[i].capacity) * sizeof(Slot);
    }
    return result;
  }

 private:
  struct Slot {
    uint32 a;
    uint32 b;
    uint32 c;
    int32 file_id;  // 0 if the slot is empty
  };
  struct Shard {
    Slot *slots = nullptr;
    uint32 capacity = 0;
    uint32 size = 0;
  };
  // an insert rehashes at most one shard, i.e. about size() / 256 keys
  static constexpr size_t SHARD_BITS = 8;
  static constexpr size_t SHARD_COUNT = static_cast<size_t>(1) << SHARD_BITS;

  Shard *shards_ = nullptr;
  size_t size_ = 0;

  static Shard &get_shard(Shard *shards, const Key &key) {
    return shards[key.c >> (32 - SHARD_BITS)];
  }
  static const Shard &get_shard(const Shard *shards, const Key &key) {
    return shards[key.c >> (32 - SHARD_BITS)];
  }

  // returns the slot with the key or the empty slot, where the key must be inserted
  static Slot *find_slot(const Shard &shard, const Key &key) {
    auto hash = (static_cast<uint64>(key.b) << 32) | key.a;
    auto pos = static_cast<uint32>((static_cast<unsigned __int128>(hash) * shard.capacity) >> 64);
    while (true) {
      auto *slot = &shard.slots[pos];
      if (slot->file_id == 0 || (slot->a == key.a && slot->b == key.b && slot->c == key.c)) {
        return slot;
      }
      if (++pos == shard.capacity) {
        pos = 0;
      }
    }
  }

  static void grow(Shard &shard) {
    Shard new_shard;
    new_shard.capacity = shard.capacity < 16 ? (shard.capacity == 0 ? 4 : shard.capacity * 2)
                                              : shard.capacity + shard.capacity / 4;
    new_shard.slots = new Slot[new_shard.capacity]();
    for (uint32 i = 0; i < shard.capacity; i++) {
      const auto &slot = shard.slots[i];
      if (slot.file_id != 0) {
        *find_slot(new_shard, Key{slot.a, slot.b, slot.c}) = slot;
      }
    }
    new_shard.size = shard.size;
    delete[] shard.slots;
    shard = new_shard;
  }

  void clear() {
    if (shards_ != nullptr) {
      for (size_t i = 0; i < SHARD_COUNT; i++) {
        delete[] shards_[i].slots;
      }
      delete[] shards_;
      shards_ = nullptr;
    }
    size_ = 0;
  }
};

// a vector, whose elements never move: chunks of 64, 128, ..., 32768 elements, then of 32768 elements, are allocated
// at full size, so pointers to elements stay valid after push_back
template <class T>
class StableChunkedVector {
  static constexpr size_t FIRST_CHUNK_SHIFT = 6;
  static constexpr size_t GROWING_CHUNK_COUNT = 10;
  static constexpr size_t LAST_CHUNK_SHIFT = FIRST_CHUNK_SHIFT + GROWING_CHUNK_COUNT - 1;
  static constexpr size_t GROWING_CHUNKS_SIZE = ((static_cast<size_t>(1) << GROWING_CHUNK_COUNT) - 1)
                                                << FIRST_CHUNK_SHIFT;

  T **chunks_ = nullptr;
  uint32 chunk_count_ = 0;
  uint32 chunk_table_capacity_ = 0;
  size_t size_ = 0;

  static void locate(size_t index, size_t &chunk, size_t &offset) {
    if (index < GROWING_CHUNKS_SIZE) {
      auto k = static_cast<size_t>(63 - count_leading_zeroes64((index >> FIRST_CHUNK_SHIFT) + 1));
      chunk = k;
      offset = index - (((static_cast<size_t>(1) << k) - 1) << FIRST_CHUNK_SHIFT);
    } else {
      index -= GROWING_CHUNKS_SIZE;
      chunk = GROWING_CHUNK_COUNT + (index >> LAST_CHUNK_SHIFT);
      offset = index & ((static_cast<size_t>(1) << LAST_CHUNK_SHIFT) - 1);
    }
  }

  static size_t get_chunk_size(size_t chunk) {
    return static_cast<size_t>(1) << (chunk < GROWING_CHUNK_COUNT ? FIRST_CHUNK_SHIFT + chunk : LAST_CHUNK_SHIFT);
  }

  void clear() {
    for (uint32 i = 0; i < chunk_count_; i++) {
      delete[] chunks_[i];
    }
    delete[] chunks_;
    chunks_ = nullptr;
    chunk_count_ = 0;
    chunk_table_capacity_ = 0;
    size_ = 0;
  }

 public:
  StableChunkedVector() = default;
  StableChunkedVector(const StableChunkedVector &) = delete;
  StableChunkedVector &operator=(const StableChunkedVector &) = delete;
  StableChunkedVector(StableChunkedVector &&other) noexcept
      : chunks_(std::exchange(other.chunks_, nullptr))
      , chunk_count_(std::exchange(other.chunk_count_, 0))
      , chunk_table_capacity_(std::exchange(other.chunk_table_capacity_, 0))
      , size_(std::exchange(other.size_, 0)) {
  }
  StableChunkedVector &operator=(StableChunkedVector &&other) noexcept {
    if (this != &other) {
      clear();
      chunks_ = std::exchange(other.chunks_, nullptr);
      chunk_count_ = std::exchange(other.chunk_count_, 0);
      chunk_table_capacity_ = std::exchange(other.chunk_table_capacity_, 0);
      size_ = std::exchange(other.size_, 0);
    }
    return *this;
  }
  ~StableChunkedVector() {
    clear();
  }

  void push_back(T value) {
    size_t chunk;
    size_t offset;
    locate(size_, chunk, offset);
    if (chunk == chunk_count_) {
      if (chunk_count_ == chunk_table_capacity_) {
        auto new_capacity = chunk_table_capacity_ == 0 ? 16 : chunk_table_capacity_ * 2;
        auto *new_chunks = new T *[new_capacity];
        for (uint32 i = 0; i < chunk_count_; i++) {
          new_chunks[i] = chunks_[i];
        }
        delete[] chunks_;
        chunks_ = new_chunks;
        chunk_table_capacity_ = new_capacity;
      }
      chunks_[chunk_count_++] = new T[get_chunk_size(chunk)]();
    }
    chunks_[chunk][offset] = std::move(value);
    size_++;
  }

  T &operator[](size_t index) {
    size_t chunk;
    size_t offset;
    locate(index, chunk, offset);
    return chunks_[chunk][offset];
  }

  const T &operator[](size_t index) const {
    size_t chunk;
    size_t offset;
    locate(index, chunk, offset);
    return chunks_[chunk][offset];
  }

  size_t size() const {
    return size_;
  }

  bool empty() const {
    return size_ == 0;
  }

  size_t get_memory_size() const {
    size_t result = chunk_table_capacity_ * sizeof(T *);
    for (uint32 i = 0; i < chunk_count_; i++) {
      result += get_chunk_size(i) * sizeof(T);
    }
    return result;
  }
};

}  // namespace td

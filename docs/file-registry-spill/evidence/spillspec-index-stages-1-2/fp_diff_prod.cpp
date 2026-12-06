// Differential test: FpIndex keyed by fp_remote/fp_local/fp_generate must reproduce std::map<Key, FileId> exactly.
// 1) all-pairs check on a pool built from small value domains: map-equivalence <=> equal fingerprint;
// 2) random operation sequences (find / insert-if-absent / assign-if-present) on std::map and FpIndex side by side.
#include "fp_keys.h"
#include "td/telegram/files/FileLocationIndex.h"

// the fingerprint of the proposed patch: FileLocation.h hash_key / hash_location_key + FileLocationIndex::get_key
template <class KeyT>
static spec::Fp96 prod_fp(const KeyT &location, spec::FpKey seed) {
  auto k = td::FileLocationIndex::get_key(location, td::FileLocationIndex::Seed{seed.k0, seed.k1});
  return spec::Fp96{k.a, k.b, k.c};
}

#include "td/telegram/DialogId.h"
#include "td/telegram/files/FileId.h"
#include "td/telegram/files/FileType.h"
#include "td/telegram/UserId.h"
#include "td/utils/Random.h"

#include <cstdio>

using namespace td;
using spec::Fp96;

static uint32 rnd(uint32 n) {
  return Random::fast_uint32() % n;
}

static string rnd_ref() {
  switch (rnd(3)) {
    case 0:
      return string();
    case 1:
      return string("#");
    default: {
      string s(29, '\0');
      Random::secure_bytes(MutableSlice(s));
      return s;
    }
  }
}

static DcId rnd_dc() {
  switch (rnd(5)) {
    case 0: return DcId::internal(1);
    case 1: return DcId::internal(2);
    case 2: return DcId::internal(4);
    case 3: return DcId::external(2);
    default: return DcId::main();
  }
}

static vector<FileType> types_of_class(std::initializer_list<FileTypeClass> classes) {
  vector<FileType> r;
  for (int32 i = 0; i < static_cast<int32>(FileType::Size); i++) {
    auto t = static_cast<FileType>(i);
    for (auto c : classes) {
      if (get_file_type_class(t) == c) {
        r.push_back(t);
      }
    }
  }
  return r;
}

static int counts[16];

static FullRemoteFileLocation rnd_remote() {
  static auto common_types = types_of_class({FileTypeClass::Document, FileTypeClass::Secure, FileTypeClass::Encrypted});
  static const FileType thumb_types[] = {FileType::Photo, FileType::Thumbnail, FileType::PhotoStory,
                                         FileType::SelfDestructingPhoto};
  static const int32 thumb_letters[] = {'a', 'c', 'm', 'x', 's', 'y', 'i', 'w'};
  int64 id = 1 + rnd(4);
  int64 access_hash = static_cast<int64>(Random::fast_uint64());
  auto dc = rnd_dc();
  uint32 kind = rnd(12);
  counts[kind]++;
  DialogId dialog(UserId(static_cast<int64>(1 + rnd(1000))));
  int64 dialog_hash = static_cast<int64>(Random::fast_uint64());
  switch (kind) {
    case 0:
    case 1: {
      auto t = common_types[rnd(static_cast<uint32>(common_types.size()) < 4 ? static_cast<uint32>(common_types.size()) : 4)];
      if (rnd(4) == 0) {
        t = common_types[rnd(static_cast<uint32>(common_types.size()))];
      }
      return FullRemoteFileLocation(t, id, access_hash, dc, rnd_ref());
    }
    case 2:
      return FullRemoteFileLocation(PhotoSizeSource::thumbnail(thumb_types[rnd(4)], thumb_letters[rnd(8)]), id,
                                    access_hash, dc, rnd_ref());
    case 3:
      return FullRemoteFileLocation(PhotoSizeSource::dialog_photo(dialog, dialog_hash, rnd(2) == 0), id, access_hash,
                                    dc, rnd_ref());
    case 4: {
      auto l = FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, 'x'), id, access_hash, dc, rnd_ref());
      l.photo().source_ = PhotoSizeSource::full_legacy(1 + rnd(2), static_cast<int32>(1 + rnd(2)),
                                                       static_cast<int64>(Random::fast_uint64()));
      // FullLegacy only comes from parsed persistent ids; keep file_type Photo, as parse() would
      return l;
    }
    case 5:
      return FullRemoteFileLocation(
          PhotoSizeSource::dialog_photo_legacy(dialog, dialog_hash, rnd(2) == 0, 1 + rnd(2), static_cast<int32>(1 + rnd(2))),
          id, access_hash, dc, rnd_ref());
    case 6:
      return FullRemoteFileLocation(
          PhotoSizeSource::sticker_set_thumbnail_legacy(static_cast<int64>(Random::fast_uint64()), dialog_hash, 1 + rnd(2),
                                                        static_cast<int32>(1 + rnd(2))),
          id, access_hash, dc, rnd_ref());
    case 7:
      return FullRemoteFileLocation(
          PhotoSizeSource::sticker_set_thumbnail(1 + rnd(2), dialog_hash, static_cast<int32>(1 + rnd(2))), rnd(3), access_hash,
          dc, rnd_ref());
    case 8:
    case 9:
    case 10: {
      static const char *urls[] = {"https://a/1", "https://a/2", "https://b/1"};
      static const FileType web_types[] = {FileType::Photo, FileType::Thumbnail, FileType::Document, FileType::Temp};
      FullRemoteFileLocation l(web_types[rnd(4)], string(urls[rnd(3)]), access_hash);
      if (rnd(4) == 0) {
        l.dc_id_ = DcId::from_value(static_cast<int32>(rnd(3)));  // as parse() of a persistent id would set it
      }
      return l;
    }
    default: {
      // the same photo id as a thumbnail 'a'/'c' and as a profile photo: compare types 0/1 coincide across kinds
      if (rnd(2) == 0) {
        return FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, rnd(2) == 0 ? 'a' : 'c'), id,
                                      access_hash, dc, rnd_ref());
      }
      auto l = FullRemoteFileLocation(PhotoSizeSource::dialog_photo(dialog, dialog_hash, rnd(2) == 0), id, access_hash,
                                      dc, rnd_ref());
      l.file_type_ = FileType::Photo;  // as set_source/parse could produce; tests that file_type, not kind, decides
      return l;
    }
  }
}

static FullLocalFileLocation rnd_local() {
  static const char *paths[] = {"/data/a", "/data/b", "/data/a/", "", "/data/\xff"};
  static const FileType types[] = {FileType::Document, FileType::Photo, FileType::Video, FileType::Thumbnail};
  return FullLocalFileLocation(types[rnd(4)], string(paths[rnd(5)]), static_cast<uint64>(rnd(3)));
}

static FullGenerateFileLocation rnd_generate() {
  static const char *paths[] = {"/x", "https://u/1", "", "/x#"};
  static const char *conv[] = {"#url#", "", "#mtime#00000000000000000001#c", "#file_id#5", "#"};
  static const FileType types[] = {FileType::Document, FileType::Photo, FileType::Temp};
  return FullGenerateFileLocation(types[rnd(3)], string(paths[rnd(4)]), string(conv[rnd(5)]));
}

template <class Key, class FpFunc>
static bool run(const char *name, Key (*gen)(), FpFunc fp, size_t pool_size, size_t ops) {
  spec::FpKey seed{Random::secure_uint64(), Random::secure_uint64()};
  vector<Key> pool;
  vector<Fp96> fps;
  for (size_t i = 0; i < pool_size; i++) {
    pool.push_back(gen());
    fps.push_back(fp(pool.back(), seed));
  }
  size_t pairs = 0, equiv = 0, mismatches = 0, op_eq_mismatch = 0;
  for (size_t i = 0; i < pool_size; i++) {
    for (size_t j = i; j < pool_size; j++) {
      bool map_eq = !(pool[i] < pool[j]) && !(pool[j] < pool[i]);
      bool op_eq = pool[i] == pool[j];
      bool fp_eq = fps[i] == fps[j];
      pairs++;
      equiv += map_eq;
      mismatches += map_eq != fp_eq;
      op_eq_mismatch += map_eq != op_eq;
    }
  }
  // random operation sequence
  std::map<Key, FileId> mp;
  spec::FpIndex idx;
  size_t op_mismatches = 0, finds = 0, inserts = 0, assigns = 0;
  int32 next_id = 1;
  for (size_t n = 0; n < ops; n++) {
    size_t i = rnd(static_cast<uint32>(pool_size));
    auto it = mp.find(pool[i]);
    int32 map_v = it == mp.end() ? 0 : it->second.get();
    int32 idx_v = idx.find(fps[i]);
    finds++;
    op_mismatches += map_v != idx_v;
    switch (rnd(3)) {
      case 0:
        if (map_v == 0) {  // register_*: insert when absent
          mp.emplace(pool[i], FileId(next_id, 0));
          if (idx_v == 0) {
            idx.insert(fps[i], next_id);
          }
          next_id++;
          inserts++;
        }
        break;
      case 1:
        if (map_v != 0) {  // register_local / register_file: rewrite to the main file ID after merge
          auto v = static_cast<int32>(1 + rnd(static_cast<uint32>(next_id)));
          mp[pool[i]] = FileId(v, 0);
          if (idx_v != 0) {
            idx.assign(fps[i], v);
          }
          assigns++;
        }
        break;
      default:
        break;
    }
  }
  op_mismatches += mp.size() != idx.size();
  std::printf("%-8s pool %zu: pairs %zu, map-equivalent %zu, fp mismatches %zu, (operator== vs map-equivalence "
              "mismatches %zu); ops %zu finds / %zu inserts / %zu assigns, size %zu=%zu, mismatches %zu\n",
              name, pool_size, pairs, equiv, mismatches, op_eq_mismatch, finds, inserts, assigns, mp.size(), idx.size(),
              op_mismatches);
  return mismatches == 0 && op_mismatches == 0;
}

int main() {
  // SipHash test vectors (key 00..0f, message 00..len-1)
  {
    uint64 k0 = 0x0706050403020100ULL, k1 = 0x0f0e0d0c0b0a0908ULL;
    spec::SipHasher128 h64(k0, k1, false);
    auto r64 = h64.finish64();
    spec::SipHasher128 h128(k0, k1, true);
    uint64 lo, hi;
    h128.finish128(lo, hi);
    char msg[15];
    for (int i = 0; i < 15; i++) msg[i] = static_cast<char>(i);
    spec::SipHasher128 h64b(k0, k1, false);
    h64b.add_bytes(msg, 15);
    auto r64b = h64b.finish64();
    std::printf("siphash64(len 0) = %016llx (expect 726fdb47dd0e0e31); siphash64(len 15) = %016llx (expect "
                "a129ca6149be45e5); siphash128(len 0) = %016llx %016llx (expect e6a825ba047f81a3 930255c71472f66d)\n",
                (unsigned long long)r64, (unsigned long long)r64b, (unsigned long long)lo, (unsigned long long)hi);
  }
  bool ok = true;
  for (int round = 0; round < 3; round++) {
    ok &= run<FullRemoteFileLocation>("remote", rnd_remote, prod_fp<FullRemoteFileLocation>, 3000, 2000000);
    ok &= run<FullLocalFileLocation>("local", rnd_local, prod_fp<FullLocalFileLocation>, 1500, 300000);
    ok &= run<FullGenerateFileLocation>("generate", rnd_generate, prod_fp<FullGenerateFileLocation>, 1500, 300000);
  }
  std::printf("remote kinds generated:");
  for (int i = 0; i < 12; i++) std::printf(" %d", counts[i]);
  std::printf("\n%s\n", ok ? "ALL EXACT" : "MISMATCH");
  return ok ? 0 : 1;
}

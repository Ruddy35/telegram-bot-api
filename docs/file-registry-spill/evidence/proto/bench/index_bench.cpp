// Heap per entry of a compact remote-location index (td::FlatHashMap, 24-byte key) vs std::map<FullRemoteFileLocation>.
#include "td/utils/FlatHashMap.h"
#include "td/utils/HashTableUtils.h"
#include "td/utils/Random.h"
#include "td/utils/common.h"
#include <cstdio>
#include <malloc.h>
using namespace td;
struct CompactRemoteKey {  // fields compared by FullRemoteFileLocation::operator== (FileLocation.h:538) for non-web files
  int64 id;
  int64 photo_volume_id;   // PhotoSizeSource compare volume id (0 for documents)
  int32 photo_local_id;    // PhotoSizeSource compare local id
  uint8 variant;           // Photo/Common
  uint8 photo_compare_type;
  uint8 file_type;
  uint8 dc_id;
  bool operator==(const CompactRemoteKey &o) const {
    return id == o.id && photo_volume_id == o.photo_volume_id && photo_local_id == o.photo_local_id &&
           variant == o.variant && photo_compare_type == o.photo_compare_type && file_type == o.file_type && dc_id == o.dc_id;
  }
};
struct CompactRemoteKeyHash {
  uint32 operator()(const CompactRemoteKey &k) const {
    return combine_hashes(combine_hashes(Hash<int64>()(k.id), Hash<int64>()(k.photo_volume_id)),
                          Hash<int32>()(k.photo_local_id ^ (k.file_type << 8) ^ (k.dc_id << 16) ^ (k.photo_compare_type << 24)));
  }
};
static size_t heap_used() { struct mallinfo2 mi = mallinfo2(); return mi.uordblks + mi.hblkhd; }
int main() {
  for (int n : {100000, 700000, 1000000}) {
    FlatHashMap<CompactRemoteKey, int32, CompactRemoteKeyHash> m;
    size_t h0 = heap_used();
    for (int i = 0; i < n; i++) m[CompactRemoteKey{static_cast<int64>(Random::fast_uint64()), 0, 0, 2, 0, 9, 2}] = i + 1;
    std::printf("FlatHashMap<24-byte key, int32> n=%7d sizeof(key)=%zu: %.1f B per entry\n", n, sizeof(CompactRemoteKey), double(heap_used() - h0) / n);
  }
  return 0;
}

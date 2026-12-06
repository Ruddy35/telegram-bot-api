// Canonical encodings of exactly the fields compared by operator< / operator== of the three location key types.
// In the real patch these functions belong in FileLocation.h next to the comparison operators (they need dc_id_
// of web locations, which has no public accessor); here private members are opened for the experiment.
#pragma once

#include <map>
#include <string>
#include <vector>
#include <tuple>
#include <utility>

#define private public
#include "td/telegram/files/FileLocation.h"
#undef private

#include "fp_index.h"

namespace spec {

struct FpKey {
  uint64 k0, k1;
};

inline Fp96 fp_remote(const td::FullRemoteFileLocation &l, FpKey key) {
  SipHasher128 h(key.k0, key.k1);
  h.add_u8('R');
  h.add_u8(1);  // encoding version
  auto offset = l.variant_.get_offset();  // 0 web, 1 photo, 2 common
  h.add_u8(static_cast<uint8>(offset));
  h.add_u32(static_cast<uint32>(static_cast<int32>(l.file_type_)));
#ifndef MUTATE
#define MUTATE 0
#endif
  if (!(MUTATE == 2 && offset == 0)) {
    h.add_u32(static_cast<uint32>(l.dc_id_.get_value()));  // compared for every variant, web included
  }
  if (MUTATE != 1) {
    h.add_u8(l.dc_id_.is_external() ? 1 : 0);
  }
  if (MUTATE == 4) {
    h.add_str(l.file_reference_);
  }
  switch (offset) {
    case 0:
      h.add_str(l.web().url_);
      break;
    case 1:
      if (!(MUTATE == 5 && l.photo().source_.get_type("m") == td::PhotoSizeSource::Type::StickerSetThumbnailVersion)) {
        h.add_u64(static_cast<uint64>(l.photo().id_));
      }
      if (MUTATE == 3) {
        h.add_u32(static_cast<uint32>(l.photo().source_.get_type("m")));
      }
      // get_unique: 1 byte compare type, or volume_id + local_id (12 B), or 0x02 + set id + version (13 B)
      h.add_str(l.photo().source_.get_unique("fp_remote"));
      break;
    case 2:
      h.add_u64(static_cast<uint64>(l.common().id_));
      break;
    default:
      UNREACHABLE();
  }
  uint64 lo, hi;
  h.finish128(lo, hi);
  return to_fp96(lo, hi);
}

inline Fp96 fp_local(const td::FullLocalFileLocation &l, FpKey key) {
  SipHasher128 h(key.k0, key.k1);
  h.add_u8('L');
  h.add_u8(1);
  h.add_u64(l.mtime_nsec_);
  h.add_u32(static_cast<uint32>(static_cast<int32>(l.file_type_)));
  h.add_str(l.path_);
  uint64 lo, hi;
  h.finish128(lo, hi);
  return to_fp96(lo, hi);
}

inline Fp96 fp_generate(const td::FullGenerateFileLocation &l, FpKey key) {
  SipHasher128 h(key.k0, key.k1);
  h.add_u8('G');
  h.add_u8(1);
  h.add_u32(static_cast<uint32>(static_cast<int32>(l.file_type_)));
  h.add_str(l.original_path_);
  h.add_str(l.conversion_);
  uint64 lo, hi;
  h.finish128(lo, hi);
  return to_fp96(lo, hi);
}

}  // namespace spec

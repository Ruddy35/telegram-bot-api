// Shows which fields of TDLib file locations operator== (and so std::map and any verify built on it) ignores,
// while TL serialization (persistent ids, as_input_*) needs them. Built against the build-pr3 TDLib headers/libs.
#include "td/telegram/DialogId.h"
#include "td/telegram/files/FileId.h"
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileLocation.hpp"
#include "td/telegram/files/FileType.h"
#include "td/telegram/net/DcId.h"
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/PhotoSizeSource.hpp"
#include "td/telegram/UserId.h"

#include "td/utils/tl_helpers.h"

#include <cstdio>
#include <map>

using namespace td;

static void report(const char *what, const FullRemoteFileLocation &a, const FullRemoteFileLocation &b) {
  std::map<FullRemoteFileLocation, int> m;
  m[a] = 1;
  bool map_hit = m.count(b) != 0;
  std::printf("%-58s operator== %-5s  std::map hit %-5s  serialize() equal %-5s\n", what, a == b ? "true" : "false",
              map_hit ? "true" : "false", serialize(a) == serialize(b) ? "true" : "false");
}

int main() {
  auto dc = DcId::internal(2);
  report("Document: access_hash and file_reference differ",
         FullRemoteFileLocation(FileType::Document, 111, 222, dc, string(25, 'a')),
         FullRemoteFileLocation(FileType::Document, 111, 999, dc, string(25, 'b')));
  report("Photo thumbnail 'x': access_hash differs",
         FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, 'x'), 111, 222, dc, "r"),
         FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, 'x'), 111, 333, dc, "r"));
  report("Profile photo small: dialog_access_hash differs",
         FullRemoteFileLocation(PhotoSizeSource::dialog_photo(DialogId(UserId(int64{5})), 1, false), 111, 0, dc, ""),
         FullRemoteFileLocation(PhotoSizeSource::dialog_photo(DialogId(UserId(int64{5})), 2, false), 111, 0, dc, ""));
  report("Profile photo small vs thumbnail 'a' of the same photo id",
         FullRemoteFileLocation(PhotoSizeSource::dialog_photo(DialogId(UserId(int64{5})), 1, false), 111, 0, dc, ""),
         FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, 'a'), 111, 0, dc, ""));
  report("Sticker set thumbnail v7: set access_hash differs",
         FullRemoteFileLocation(PhotoSizeSource::sticker_set_thumbnail(77, 1, 7), 111, 0, dc, ""),
         FullRemoteFileLocation(PhotoSizeSource::sticker_set_thumbnail(77, 2, 7), 111, 0, dc, ""));
  report("Sticker set thumbnail legacy: set access_hash differs",
         FullRemoteFileLocation(PhotoSizeSource::sticker_set_thumbnail_legacy(77, 1, 9, 8), 111, 0, dc, ""),
         FullRemoteFileLocation(PhotoSizeSource::sticker_set_thumbnail_legacy(77, 2, 9, 8), 111, 0, dc, ""));
  report("Web file: access_hash differs", FullRemoteFileLocation(FileType::Photo, string("https://a/b.jpg"), 1),
         FullRemoteFileLocation(FileType::Photo, string("https://a/b.jpg"), 2));
  report("Document: dc 2 vs dc 4", FullRemoteFileLocation(FileType::Document, 111, 222, dc, ""),
         FullRemoteFileLocation(FileType::Document, 111, 222, DcId::internal(4), ""));
  std::printf("FileType::Size = %d (5-bit field in compact.h holds 0..31)\n", static_cast<int>(FileType::Size));
  std::printf("PhotoSizeSource types = %d; compression/rec.h models 3 of them (Thumbnail, DialogPhotoSmall/Big)\n",
              static_cast<int>(PhotoSizeSource::Type::StickerSetThumbnailVersion) + 1);
  return 0;
}

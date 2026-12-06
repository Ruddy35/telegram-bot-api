#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/PhotoSizeSource.hpp"
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileLocation.hpp"
#include "td/telegram/logevent/LogEvent.h"
#include "td/telegram/Version.h"
#include "td/utils/tl_helpers.h"
namespace td {
Status k5_decode_spec(Slice data, PhotoSizeSource &src) {
#ifdef SPEC_LITERAL
  return td::unserialize(src, data);   // spec 7.5.5: "td::unserialize for 5"
#else
  log_event::WithVersion<TlParser> parser(data);
  parser.set_version(static_cast<int32>(Version::Next) - 1);
  td::parse(src, parser);
  parser.fetch_end();
  return parser.get_status();
#endif
}
}
int main() {
  auto s = td::PhotoSizeSource::sticker_set_thumbnail(1, 2, 3);
  auto data = td::serialize(s);
  td::PhotoSizeSource out;
  auto st = td::k5_decode_spec(data, out);
  return st.is_ok() && out == s ? 0 : 1;
}

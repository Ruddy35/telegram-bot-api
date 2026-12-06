#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/PhotoSizeSource.hpp"
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileLocation.hpp"
#include "td/telegram/logevent/LogEvent.h"
#include "td/telegram/Version.h"
#include "td/utils/tl_helpers.h"
#include "td/utils/tl_parsers.h"
namespace td {
Status test_plain(Slice data) {
  PhotoSizeSource s;
  return unserialize(s, data);   // spec 7.5.5 rule 1, K = 5
}
Status test_versioned(Slice data) {
  PhotoSizeSource s;
  log_event::WithVersion<TlParser> parser(data);
  parser.set_version(static_cast<int32>(Version::Next) - 1);
  s.parse(parser);
  parser.fetch_end();
  return parser.get_status();
}
string test_store(const PhotoSizeSource &s) { return serialize(s); }
}

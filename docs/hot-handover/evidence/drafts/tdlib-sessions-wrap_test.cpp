// Checks that the Session.cpp wrapper emits invokeWithoutUpdates + the exact bytes CryptoStorer.h emits for the query
// (plain, or gzip_packed exactly as mtproto_api::gzip_packed via TLObjectStorer), and that gunzip restores the query.
#include "td/mtproto/mtproto_api.h"
#include "td/telegram/telegram_api.h"
#include "td/tl/TlObject.h"
#include "td/utils/buffer.h"
#include "td/utils/common.h"
#include "td/utils/Gzip.h"
#include "td/utils/logging.h"
#include "td/utils/Storer.h"
#include "td/utils/tl_parsers.h"
#include "td/utils/tl_storers.h"
#include "td/utils/as.h"
#include "td/mtproto/utils.h"
#include <cstdio>
using namespace td;
static BufferSlice wrap(BufferSlice packet, bool gzip_flag) {  // copy of the patched code
  auto wrap = [&](auto &storer) {
    storer.store_binary(static_cast<int32>(0xbf9459b7));
    if (gzip_flag) {
      storer.store_binary(static_cast<int32>(0x3072cfa1));
      storer.store_string(packet.as_slice());
    } else {
      storer.store_slice(packet.as_slice());
    }
  };
  TlStorerCalcLength calc;
  wrap(calc);
  BufferSlice wrapped(calc.get_length());
  TlStorerUnsafe storer(wrapped.as_mutable_slice().ubegin());
  wrap(storer);
  return wrapped;
}
static string reference(Slice data, bool gzip_flag) {  // what CryptoStorer.h QueryImpl stores as data
  mtproto_api::gzip_packed packed(data);
  auto plain_storer = create_storer(data);
  auto gzip_storer = TLObjectStorer<mtproto_api::gzip_packed>(packed);
  const Storer &s = gzip_flag ? static_cast<const Storer &>(gzip_storer) : static_cast<const Storer &>(plain_storer);
  string r(s.size(), '\0');
  s.store(MutableSlice(r).ubegin());
  return r;
}
int main() {
  int fails = 0;
  for (int len : {0, 1, 3, 4, 253, 254, 255, 256, 1000, 70000}) {
    for (bool gz : {false, true}) {
      string q(static_cast<size_t>(gz ? len : len / 4 * 4) + 4, 'a');  // TL data is 4-aligned
      for (size_t i = 0; i < q.size(); i++) q[i] = static_cast<char>((i * 7919) % 251);
      BufferSlice data(q);
      if (gz) { data = gzencode(data.as_slice(), 2.0); if (data.empty()) { std::printf("gz fail\n"); return 1; } }
      auto ref = reference(data.as_slice(), gz);
      auto w = wrap(data.copy(), gz);
      bool ok = w.size() == ref.size() + 4 && as<uint32>(w.as_slice().ubegin()) == 0xbf9459b7u &&
                w.as_slice().substr(4) == Slice(ref) && w.size() % 4 == 0;
      if (ok && gz) {
        TlParser p(w.as_slice().substr(8));
        auto bytes = p.fetch_string<Slice>();
        p.fetch_end();
        ok = !p.get_error() && gzdecode(bytes).as_slice() == Slice(q);
      } else if (ok) {
        ok = w.as_slice().substr(4) == Slice(q);
      }
      if (!ok) fails++;
      std::printf("len=%zu gzip=%d size=%zu %s\n", q.size(), gz, w.size(), ok ? "OK" : "FAIL");
    }
  }
  std::printf("%s\n", fails ? "FAILED" : "ALL OK");
  return fails != 0;
}

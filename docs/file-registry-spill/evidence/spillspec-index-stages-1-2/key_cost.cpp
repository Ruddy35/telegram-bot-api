// Cost of FileLocationIndex::get_key (byte-wise SipHash-2-4-128 in the proposed header) and a known-answer check
// against the block implementation of the experiment.
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileLocationIndex.h"
#include "td/utils/Random.h"
#include <time.h>
#include <cstdio>
using namespace td;
static double now_ns() { timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e9 + ts.tv_nsec; }
int main() {
  // known answer: SipHash-2-4-128 of the empty message with key 00..0f
  FileLocationHasher h(0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL);
  uint64 lo, hi;
  h.finish(lo, hi);
  std::printf("siphash128(empty) %016llx %016llx (expect e6a825ba047f81a3 930255c71472f66d)\n", (unsigned long long)lo, (unsigned long long)hi);
  FileLocationIndex::Seed seed{Random::secure_uint64(), Random::secure_uint64()};
  FullRemoteFileLocation doc(FileType::Document, 123456789012345, 1, DcId::internal(2), string(29, 'r'));
  FullRemoteFileLocation photo(PhotoSizeSource::thumbnail(FileType::Photo, 'x'), 123456789012345, 1, DcId::internal(2), string(29, 'r'));
  FullRemoteFileLocation web(FileType::Photo, string("https://example.com/images/12345678901234567890.jpg"), 1);
  FullLocalFileLocation local(FileType::Document, "/var/lib/telegram-bot-api/123456789:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA/documents/file_123.pdf", 1700000000123456789ULL);
  FullGenerateFileLocation gen(FileType::Document, "https://example.com/files/report-2026-12.pdf", "#url#");
  auto run = [&](const char *name, auto &&f) {
    const int N = 2000000; uint32 sink = 0; double t0 = now_ns();
    for (int i = 0; i < N; i++) sink += f().a;
    std::printf("  %-34s %6.1f ns (sink %u)\n", name, (now_ns() - t0) / N, sink & 1);
  };
  run("document", [&] { return FileLocationIndex::get_key(doc, seed); });
  run("photo size", [&] { return FileLocationIndex::get_key(photo, seed); });
  run("web (url 52 B)", [&] { return FileLocationIndex::get_key(web, seed); });
  run("local (path 101 B)", [&] { return FileLocationIndex::get_key(local, seed); });
  run("generate (#url#, url 44 B)", [&] { return FileLocationIndex::get_key(gen, seed); });
}

// Restore-latency micro-benchmark for spilled FileNodes, built against TDLib 1.8.67 headers/static libs.
// Measures the CPU cost of turning a spilled record back into a FileNode (decompress + FileData::parse + FileNode
// construction) and the end-to-end latency including the read from a page-cache-hit file, a cold buffered read and an
// O_DIRECT read on this machine's disk.
#include "td/telegram/files/FileData.hpp"
#include "td/telegram/files/FileManager.h"
#include "td/telegram/logevent/LogEvent.h"
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/Version.h"

#include "td/utils/common.h"
#include "td/utils/Random.h"
#include "td/utils/tl_helpers.h"
#include "td/utils/tl_parsers.h"

#include <lz4.h>
#include <zdict.h>
#include <zstd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace td;

static double now_us() {
  return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static string rand_bytes(size_t n) {
  string s(n, '\0');
  for (auto &c : s) {
    c = static_cast<char>(Random::fast(0, 255));
  }
  return s;
}

static FileData make_record(int i) {
  FileData d;
  int kind = Random::fast(0, 99);
  int dc = Random::fast(1, 5);
  int64 id = static_cast<int64>(Random::fast_uint64() >> 1);
  int64 access_hash = static_cast<int64>(Random::fast_uint64());
  string file_reference = rand_bytes(Random::fast(0, 3) == 0 ? 25 : 29);
  FileType type;
  if (kind < 55) {
    // photo size: one of the 3-4 sizes of a photo
    type = FileType::Photo;
    static const char sizes[] = {'s', 'm', 'x', 'y', 'w'};
    auto source = PhotoSizeSource::thumbnail(FileType::Photo, sizes[Random::fast(0, 4)]);
    d.remote_ = RemoteFileLocation(FullRemoteFileLocation(source, id, access_hash, DcId::internal(dc), file_reference));
    d.size_ = Random::fast(2000, 400000);
  } else if (kind < 70) {
    // thumbnail of a document/video/sticker
    type = FileType::Thumbnail;
    auto source = PhotoSizeSource::thumbnail(FileType::Thumbnail, 'm');
    d.remote_ = RemoteFileLocation(FullRemoteFileLocation(source, id, access_hash, DcId::internal(dc), file_reference));
    d.size_ = Random::fast(1000, 20000);
  } else {
    static const FileType doc_types[] = {FileType::Document, FileType::Video, FileType::Sticker, FileType::Audio,
                                         FileType::VoiceNote, FileType::Animation};
    type = doc_types[Random::fast(0, 5)];
    d.remote_ = RemoteFileLocation(FullRemoteFileLocation(type, id, access_hash, DcId::internal(dc), file_reference));
    d.size_ = Random::fast(5000, 50000000);
    static const char *names[] = {"document.pdf", "IMG_20241128_123456.jpg", "video.mp4", "sticker.webp",
                                  "audio_2024-11-28_12-34-56.ogg", "report_final_v2.xlsx", "animation.gif.mp4"};
    d.remote_name_ = names[Random::fast(0, 6)];
  }
  if (Random::fast(0, 1) == 0) {
    d.owner_dialog_id_ = DialogId(static_cast<int64>(Random::fast(1, 2000000000)));
  }
  if (Random::fast(0, 4) == 0) {
    // downloaded by getFile: full local location
    d.local_ = LocalFileLocation(type, PSTRING() << "/var/lib/telegram-bot-api/1234567890/" << (kind < 70 ? "photos" : "documents")
                                                 << "/file_" << i << ".jpg",
                                 static_cast<uint64>(1732800000) * 1000000000 + Random::fast(0, 999999999));
  }
  return d;
}

struct Stats {
  std::vector<double> v;
  void add(double x) {
    v.push_back(x);
  }
  void print(const char *name) {
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (auto x : v) {
      sum += x;
    }
    auto q = [&](double p) { return v[std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size())))]; };
    std::printf("%-44s n=%7zu mean=%8.2f p50=%8.2f p90=%8.2f p99=%8.2f p99.9=%8.2f max=%9.2f us\n", name, v.size(),
                sum / static_cast<double>(v.size()), q(0.5), q(0.9), q(0.99), q(0.999), v.back());
  }
};

static size_t g_sink = 0;

static void parse_and_build(Slice data, std::vector<unique_ptr<FileNode>> &nodes, int i) {
  log_event::WithVersion<TlParser> parser(data);
  parser.set_version(static_cast<int32>(Version::Initial));
  FileData d;
  d.parse(parser, false);
  parser.fetch_end();
  if (parser.get_status().is_error()) {
    std::fprintf(stderr, "parse error %s\n", parser.get_status().message().c_str());
    std::exit(1);
  }
  auto node = td::make_unique<FileNode>(std::move(d.local_), NewRemoteFileLocation(std::move(d.remote_), FileLocationSource::FromServer),
                                        std::move(d.generate_), d.size_, d.expected_size_, std::move(d.remote_name_),
                                        std::move(d.url_), d.owner_dialog_id_, std::move(d.encryption_key_),
                                        FileId(i + 1, 0), static_cast<int8>(1));
  g_sink += static_cast<size_t>(node->suggested_path().size());
  nodes[i] = std::move(node);
}

int main(int argc, char **argv) {
  int n = argc > 1 ? std::atoi(argv[1]) : 665053;
  string path = argc > 2 ? argv[2] : "spill_records.dat";
  int samples = argc > 3 ? std::atoi(argv[3]) : 200000;
  int cold_samples = argc > 4 ? std::atoi(argv[4]) : 6000;

  std::vector<string> raw(n);
  size_t raw_total = 0;
  for (int i = 0; i < n; i++) {
    raw[i] = serialize(make_record(i));
    raw_total += raw[i].size();
  }
  std::printf("records=%d raw serialized FileData mean=%.1f bytes\n", n, static_cast<double>(raw_total) / n);

  // compressors
  std::vector<string> lz4c(n), zc(n), zdc(n);
  size_t lz4_total = 0, z_total = 0, zd_total = 0;
  for (int i = 0; i < n; i++) {
    string buf(LZ4_compressBound(static_cast<int>(raw[i].size())), '\0');
    int len = LZ4_compress_default(raw[i].data(), &buf[0], static_cast<int>(raw[i].size()), static_cast<int>(buf.size()));
    buf.resize(len);
    lz4_total += buf.size();
    lz4c[i] = std::move(buf);
  }
  ZSTD_CCtx *cctx = ZSTD_createCCtx();
  for (int i = 0; i < n; i++) {
    string buf(ZSTD_compressBound(raw[i].size()), '\0');
    size_t len = ZSTD_compressCCtx(cctx, &buf[0], buf.size(), raw[i].data(), raw[i].size(), 3);
    buf.resize(len);
    z_total += buf.size();
    zc[i] = std::move(buf);
  }
  // dictionary trained on 20000 samples
  int train_n = std::min(n, 20000);
  string train_buf;
  std::vector<size_t> train_sizes;
  for (int i = 0; i < train_n; i++) {
    train_buf += raw[i];
    train_sizes.push_back(raw[i].size());
  }
  string dict(16384, '\0');
  size_t dict_len = ZDICT_trainFromBuffer(&dict[0], dict.size(), train_buf.data(), train_sizes.data(),
                                          static_cast<unsigned>(train_n));
  if (ZDICT_isError(dict_len)) {
    std::fprintf(stderr, "dict error %s\n", ZDICT_getErrorName(dict_len));
    return 1;
  }
  dict.resize(dict_len);
  ZSTD_CDict *cdict = ZSTD_createCDict(dict.data(), dict.size(), 3);
  ZSTD_DDict *ddict = ZSTD_createDDict(dict.data(), dict.size());
  for (int i = 0; i < n; i++) {
    string buf(ZSTD_compressBound(raw[i].size()), '\0');
    size_t len = ZSTD_compress_usingCDict(cctx, &buf[0], buf.size(), raw[i].data(), raw[i].size(), cdict);
    buf.resize(len);
    zd_total += buf.size();
    zdc[i] = std::move(buf);
  }
  std::printf("compressed mean: lz4=%.1f zstd3=%.1f zstd3+dict(%zu B)=%.1f bytes\n", static_cast<double>(lz4_total) / n,
              static_cast<double>(z_total) / n, dict_len, static_cast<double>(zd_total) / n);

  std::vector<int> order(samples);
  for (auto &x : order) {
    x = Random::fast(0, n - 1);
  }
  std::vector<unique_ptr<FileNode>> nodes(n);
  ZSTD_DCtx *dctx = ZSTD_createDCtx();
  string out(4096, '\0');

  {
    Stats s;
    for (int k = 0; k < samples; k++) {
      int i = order[k];
      double t0 = now_us();
      parse_and_build(raw[i], nodes, i);
      s.add(now_us() - t0);
    }
    s.print("CPU: parse+build FileNode (raw)");
  }
  for (auto &p : nodes) p.reset();
  {
    Stats s;
    for (int k = 0; k < samples; k++) {
      int i = order[k];
      double t0 = now_us();
      int len = LZ4_decompress_safe(lz4c[i].data(), &out[0], static_cast<int>(lz4c[i].size()), static_cast<int>(out.size()));
      parse_and_build(Slice(out.data(), len), nodes, i);
      s.add(now_us() - t0);
    }
    s.print("CPU: lz4 decompress+parse+build");
  }
  for (auto &p : nodes) p.reset();
  {
    Stats s;
    for (int k = 0; k < samples; k++) {
      int i = order[k];
      double t0 = now_us();
      size_t len = ZSTD_decompressDCtx(dctx, &out[0], out.size(), zc[i].data(), zc[i].size());
      parse_and_build(Slice(out.data(), len), nodes, i);
      s.add(now_us() - t0);
    }
    s.print("CPU: zstd3 decompress+parse+build");
  }
  for (auto &p : nodes) p.reset();
  {
    Stats s, sd;
    for (int k = 0; k < samples; k++) {
      int i = order[k];
      double t0 = now_us();
      size_t len = ZSTD_decompress_usingDDict(dctx, &out[0], out.size(), zdc[i].data(), zdc[i].size(), ddict);
      double t1 = now_us();
      parse_and_build(Slice(out.data(), len), nodes, i);
      s.add(now_us() - t0);
      sd.add(t1 - t0);
    }
    sd.print("CPU: zstd3+dict decompress only");
    s.print("CPU: zstd3+dict decompress+parse+build");
  }
  for (auto &p : nodes) p.reset();

  // file with zstd+dict records, never crossing a 4 KiB page
  std::vector<std::pair<uint64, uint32>> index(n);
  {
    int fd = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
    string page;
    uint64 page_base = 0;
    for (int i = 0; i < n; i++) {
      if (page.size() + zdc[i].size() > 4096) {
        page.resize(4096, '\0');
        if (::write(fd, page.data(), page.size()) != 4096) return 1;
        page_base += 4096;
        page.clear();
      }
      index[i] = {page_base + page.size(), static_cast<uint32>(zdc[i].size())};
      page += zdc[i];
    }
    page.resize(4096, '\0');
    if (::write(fd, page.data(), page.size()) != 4096) return 1;
    ::fsync(fd);
    ::close(fd);
    struct stat st;
    ::stat(path.c_str(), &st);
    std::printf("spill file: %lld bytes, %lld pages of 4 KiB\n", static_cast<long long>(st.st_size),
                static_cast<long long>(st.st_size / 4096));
  }
  auto end_to_end = [&](const char *name, int fd, bool direct, int count, bool drop_each_batch) {
    Stats s;
    alignas(4096) static char page[8192];
    for (int k = 0; k < count; k++) {
      if (drop_each_batch && k % 1000 == 0) {
        ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
      }
      int i = Random::fast(0, n - 1);
      double t0 = now_us();
      const char *rec;
      if (direct) {
        uint64 base = index[i].first & ~static_cast<uint64>(4095);
        if (::pread(fd, page, 4096, static_cast<off_t>(base)) != 4096) {
          std::perror("pread");
          std::exit(1);
        }
        rec = page + (index[i].first - base);
      } else {
        if (::pread(fd, page, index[i].second, static_cast<off_t>(index[i].first)) != static_cast<ssize_t>(index[i].second)) {
          std::perror("pread");
          std::exit(1);
        }
        rec = page;
      }
      size_t len = ZSTD_decompress_usingDDict(dctx, &out[0], out.size(), rec, index[i].second, ddict);
      parse_and_build(Slice(out.data(), len), nodes, i);
      s.add(now_us() - t0);
    }
    s.print(name);
  };
  {
    int fd = ::open(path.c_str(), O_RDONLY);
    // warm the page cache
    string tmp(1 << 20, '\0');
    while (::read(fd, &tmp[0], tmp.size()) > 0) {
    }
    end_to_end("E2E: page-cache hit pread+zstd+parse+build", fd, false, samples, false);
    ::posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
    end_to_end("E2E: cold buffered pread (FADV_RANDOM)+...", fd, false, cold_samples, true);
    ::close(fd);
  }
  for (auto &p : nodes) p.reset();
  {
    int fd = ::open(path.c_str(), O_RDONLY | O_DIRECT);
    end_to_end("E2E: O_DIRECT 4 KiB pread+zstd+parse+build", fd, true, cold_samples * 3, false);
    ::close(fd);
  }
  std::printf("sink=%zu\n", g_sink);
  return 0;
}

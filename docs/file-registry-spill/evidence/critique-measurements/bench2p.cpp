// Compression benchmark for spilled FileNode records.
// usage: bench <fields.bin> <tl_rel.bin> <tl_abs.bin> <train_count> <what>
//   what: main | abs | c2 | lean | all
#define ZSTD_STATIC_LINKING_ONLY
#define LZ4_STATIC_LINKING_ONLY
#define LZ4_HC_STATIC_LINKING_ONLY
#include "compact.h"

#include <lz4.h>
#include <lz4hc.h>
#include <zdict.h>
#include <zstd.h>

#include <immintrin.h>

#include <algorithm>
#include <numeric>
#include <chrono>
#include <functional>
#include <map>
#include <memory>

using Clock = std::chrono::steady_clock;
static double secs(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }

// evict a memory range from all cache levels (used to model a cold restore: block, dictionary and contexts not cached)
static void flush_range(const void *p, size_t n) {
  if (!p || !n) return;
  const char *c = (const char *)((uintptr_t)p & ~(uintptr_t)63), *e = (const char *)p + n;
  for (; c < e; c += 64) _mm_clflush(c);
}
static bool g_cold = true;
static size_t g_cold_queries = 20000;

// ---------------- codecs ----------------
struct Codec {
  std::string name;
  size_t mem = 0;  // dictionary memory (CDict + DDict) or 0
  size_t dict_size = 0;
  bool inplace = false;  // uncompressed units read directly from the arena (no copy)
  size_t mem_c = 0, mem_d = 0;  // compressor-side (CDict / hashed dict) and decompressor-side (DDict / dict) memory
  virtual ~Codec() = default;
  virtual void flush_state() {}
  virtual void compress(const char *src, size_t n, std::string &dst) = 0;
  // decompress into dst (capacity cap, raw size n_raw); need = bytes of output actually needed (partial decode)
  virtual void decompress(const char *src, size_t n, char *dst, size_t n_raw, size_t need) = 0;
};
struct NoneC : Codec {
  NoneC() { name = "none"; }
  void compress(const char *src, size_t n, std::string &dst) override { dst.assign(src, n); }
  void decompress(const char *src, size_t n, char *dst, size_t, size_t need) override { memcpy(dst, src, need); }
};
struct InplaceC : NoneC {
  InplaceC() { name = "none(in-place)"; inplace = true; }
};
struct Lz4C : Codec {
  bool partial;
  explicit Lz4C(bool partial_) : partial(partial_) { name = partial ? "lz4(partial)" : "lz4"; }
  void compress(const char *src, size_t n, std::string &dst) override {
    dst.resize((size_t)LZ4_compressBound((int)n));
    int r = LZ4_compress_default(src, &dst[0], (int)n, (int)dst.size());
    dst.resize((size_t)r);
  }
  void decompress(const char *src, size_t n, char *dst, size_t n_raw, size_t need) override {
    int r = partial ? LZ4_decompress_safe_partial(src, dst, (int)n, (int)need, (int)n_raw)
                    : LZ4_decompress_safe(src, dst, (int)n, (int)n_raw);
    if (r < (int)need) { fprintf(stderr, "lz4 decode error\n"); exit(1); }
  }
};
struct Lz4HcC : Codec {
  int level; bool partial;
  std::vector<char> state;
  Lz4HcC(int l, bool p) : level(l), partial(p) {
    name = "lz4hc-" + std::to_string(l) + (p ? "(partial)" : "");
    state.resize((size_t)LZ4_sizeofStateHC());
  }
  void compress(const char *src, size_t n, std::string &dst) override {
    dst.resize((size_t)LZ4_compressBound((int)n));
    int r = LZ4_compress_HC_extStateHC(state.data(), src, &dst[0], (int)n, (int)dst.size(), level);
    dst.resize((size_t)r);
  }
  void decompress(const char *src, size_t n, char *dst, size_t n_raw, size_t need) override {
    int r = partial ? LZ4_decompress_safe_partial(src, dst, (int)n, (int)need, (int)n_raw)
                    : LZ4_decompress_safe(src, dst, (int)n, (int)n_raw);
    if (r < (int)need) { fprintf(stderr, "lz4hc decode error\n"); exit(1); }
  }
};
struct Lz4DictC : Codec {
  std::string dict;
  LZ4_stream_t *dict_stream, *work;
  bool partial;
  Lz4DictC(const std::string &d, bool p) : dict(d), partial(p) {
    name = "lz4+dict" + std::string(p ? "(partial)" : "");
    dict_size = dict.size();
    dict_stream = LZ4_createStream();
    LZ4_loadDict(dict_stream, dict.data(), (int)dict.size());
    work = LZ4_createStream();
    mem = dict.size() + sizeof(LZ4_stream_t);  // compressor side keeps the hashed dict stream
    mem_c = mem; mem_d = dict.size();
  }
  void flush_state() override { flush_range(dict.data(), dict.size()); }
  ~Lz4DictC() override { LZ4_freeStream(dict_stream); LZ4_freeStream(work); }
  void compress(const char *src, size_t n, std::string &dst) override {
    dst.resize((size_t)LZ4_compressBound((int)n));
    LZ4_resetStream_fast(work);
    LZ4_attach_dictionary(work, dict_stream);
    int r = LZ4_compress_fast_continue(work, src, &dst[0], (int)n, (int)dst.size(), 1);
    dst.resize((size_t)r);
  }
  void decompress(const char *src, size_t n, char *dst, size_t n_raw, size_t need) override {
    int r = partial ? LZ4_decompress_safe_partial_usingDict(src, dst, (int)n, (int)need, (int)n_raw, dict.data(), (int)dict.size())
                    : LZ4_decompress_safe_usingDict(src, dst, (int)n, (int)n_raw, dict.data(), (int)dict.size());
    if (r < (int)need) { fprintf(stderr, "lz4dict decode error\n"); exit(1); }
  }
};
struct ZstdC : Codec {
  int level;
  bool lean;  // magicless frame, no dictID, no checksum
  ZSTD_CCtx *cctx; ZSTD_DCtx *dctx;
  ZSTD_CDict *cdict = nullptr; ZSTD_DDict *ddict = nullptr;
  std::string dict_copy;
  ZstdC(int l, const std::string *dict, bool lean_) : level(l), lean(lean_) {
    cctx = ZSTD_createCCtx(); dctx = ZSTD_createDCtx();
    name = "zstd-" + std::to_string(l);
    if (dict) {
      dict_size = dict->size();
      dict_copy = *dict;
      cdict = ZSTD_createCDict(dict->data(), dict->size(), l);
      ddict = ZSTD_createDDict_byReference(dict_copy.data(), dict_copy.size());  // by reference: flushable for cold runs
      mem_c = ZSTD_sizeof_CDict(cdict);
      mem_d = ZSTD_sizeof_DDict(ddict) + dict_copy.size();
      mem = mem_c + mem_d;
      name += "+dict" + std::to_string(dict->size() / 1024) + "K";
    }
    if (lean) name += "+lean";
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, l);
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 0);
    if (lean) {
      ZSTD_CCtx_setParameter(cctx, ZSTD_c_format, ZSTD_f_zstd1_magicless);
      ZSTD_CCtx_setParameter(cctx, ZSTD_c_dictIDFlag, 0);
      ZSTD_DCtx_setParameter(dctx, ZSTD_d_format, ZSTD_f_zstd1_magicless);
    }
    if (cdict) ZSTD_CCtx_refCDict(cctx, cdict);
    if (ddict) ZSTD_DCtx_refDDict(dctx, ddict);
  }
  void flush_state() override {
    flush_range(dctx, ZSTD_sizeof_DCtx(dctx));
    if (ddict) { flush_range(ddict, ZSTD_sizeof_DDict(ddict)); flush_range(dict_copy.data(), dict_copy.size()); }
  }
  ~ZstdC() override {
    ZSTD_freeCCtx(cctx); ZSTD_freeDCtx(dctx);
    if (cdict) ZSTD_freeCDict(cdict);
    if (ddict) ZSTD_freeDDict(ddict);
  }
  void compress(const char *src, size_t n, std::string &dst) override {
    dst.resize(ZSTD_compressBound(n));
    size_t r = ZSTD_compress2(cctx, &dst[0], dst.size(), src, n);
    if (ZSTD_isError(r)) { fprintf(stderr, "zstd: %s\n", ZSTD_getErrorName(r)); exit(1); }
    dst.resize(r);
  }
  void decompress(const char *src, size_t n, char *dst, size_t n_raw, size_t) override {
    size_t r = ZSTD_decompressDCtx(dctx, dst, n_raw, src, n);
    if (ZSTD_isError(r) || r != n_raw) { fprintf(stderr, "zstd decode: %s\n", ZSTD_getErrorName(r)); exit(1); }
  }
};

static std::string train_dict(const std::vector<std::string> &samples, size_t size) {
  std::string all; std::vector<size_t> sizes;
  for (auto &s : samples) { all += s; sizes.push_back(s.size()); }
  std::string dict(size, '\0');
  size_t r = ZDICT_trainFromBuffer(&dict[0], size, all.data(), sizes.data(), (unsigned)sizes.size());
  if (ZDICT_isError(r)) { fprintf(stderr, "ZDICT: %s\n", ZDICT_getErrorName(r)); exit(1); }
  dict.resize(r);
  return dict;
}

// ---------------- storage units ----------------
struct Store {
  std::vector<std::string> raw_units;   // records (per-record mode) or raw blocks
  std::vector<uint32_t> unit_of, slot_of;  // per record
  size_t raw_record_bytes = 0;
  bool blocks = false;
};
// block layout: [u16 n][u16 off[0..n]] records... (offsets relative to start of record area)
static Store make_blocks(const std::vector<std::string> &recs, size_t B) {
  Store s; s.blocks = B != 0;
  s.unit_of.resize(recs.size()); s.slot_of.resize(recs.size());
  for (auto &r : recs) s.raw_record_bytes += r.size();
  if (!B) {
    s.raw_units = recs;
    for (size_t i = 0; i < recs.size(); i++) s.unit_of[i] = (uint32_t)i, s.slot_of[i] = 0;
    return s;
  }
  size_t i = 0;
  while (i < recs.size()) {
    size_t j = i, bytes = 0;
    while (j < recs.size() && (j == i || 2 + 2 * (j - i + 2) + bytes + recs[j].size() <= B)) bytes += recs[j++].size();
    std::string blk;
    uint16_t n = (uint16_t)(j - i);
    blk.append((const char *)&n, 2);
    uint16_t off = 0;
    for (size_t k = i; k <= j; k++) {
      blk.append((const char *)&off, 2);
      if (k < j) off = (uint16_t)(off + recs[k].size());
    }
    for (size_t k = i; k < j; k++) {
      blk += recs[k];
      s.unit_of[k] = (uint32_t)s.raw_units.size(); s.slot_of[k] = (uint32_t)(k - i);
    }
    s.raw_units.push_back(std::move(blk));
    i = j;
  }
  return s;
}
// C2: records encoded with references to the previous record of the same block (chains bounded by 16)
static Store make_c2_blocks(const std::vector<Rec> &recs, const Ctx &c, size_t B) {
  Store s; s.blocks = true;
  s.unit_of.resize(recs.size()); s.slot_of.resize(recs.size());
  size_t i = 0;
  while (i < recs.size()) {
    std::vector<std::string> enc;
    size_t bytes = 0, chain = 0;
    size_t j = i;
    while (j < recs.size()) {
      std::string e;
      Rec dummy; dummy.file_id = 0;  // first record of a block: FileId delta from 0, no references
      if (j == i) encode(recs[j], c, &dummy, e, false);
      else encode(recs[j], c, &recs[j - 1], e, chain < 15);
      In in{(const uint8_t *)e.data()}; in.var(); uint8_t same = in.u8();
      chain = (same & 3) ? chain + 1 : 0;
      if (j > i && 2 + 2 * (j - i + 2) + bytes + e.size() > B) break;
      bytes += e.size();
      enc.push_back(std::move(e));
      j++;
    }
    std::string blk;
    uint16_t n = (uint16_t)enc.size();
    blk.append((const char *)&n, 2);
    uint16_t off = 0;
    for (size_t k = 0; k <= enc.size(); k++) {
      blk.append((const char *)&off, 2);
      if (k < enc.size()) off = (uint16_t)(off + enc[k].size());
    }
    for (size_t k = 0; k < enc.size(); k++) {
      blk += enc[k];
      s.raw_record_bytes += enc[k].size();
      s.unit_of[i + k] = (uint32_t)s.raw_units.size(); s.slot_of[i + k] = (uint32_t)k;
    }
    s.raw_units.push_back(std::move(blk));
    i = j;
  }
  return s;
}
// decode record `slot` of a raw C2 block
static void c2_get(const char *blk, uint32_t slot, uint32_t file_id, const Ctx &c, Rec &out) {
  const uint16_t *off = (const uint16_t *)(blk + 2);
  uint16_t n; memcpy(&n, blk, 2);
  const char *area = blk + 2 + 2 * (n + 1);
  uint32_t j = slot;
  auto same_of = [&](uint32_t k) { In in{(const uint8_t *)area + off[k]}; in.var(); return in.u8() & 3; };
  while (j > 0 && same_of(j)) j--;
  Rec tmp[2]; int cur = 0;
  Rec dummy; dummy.file_id = 0;
  for (uint32_t k = j; k <= slot; k++) {
    Rec &r = (k == slot) ? out : tmp[cur];
    r = Rec();
    decode((const uint8_t *)area + off[k], c, k == j ? &dummy : &tmp[cur ^ 1], true, r);
    if (k != slot) cur ^= 1;
    else break;
  }
  out.file_id = file_id;
}

struct Result {
  double disk_bpr, ratio, comp_mbs, comp_krs, p50, p99, mean;
  size_t mem;
  double cold_p50 = 0, cold_p99 = 0;
  size_t mem_c = 0, mem_d = 0;
};
static void pctl(std::vector<double> &lat, double &p50, double &p99) {
  std::sort(lat.begin(), lat.end());
  p50 = lat[lat.size() / 2]; p99 = lat[(size_t)(0.99 * (double)(lat.size() - 1))];
}

static std::vector<uint32_t> g_queries;

static Result run(Store &st, Codec &codec, size_t nrec, const std::function<void(uint32_t, const char *, size_t)> &consume) {
  // compress all units
  std::vector<std::string> comp(st.raw_units.size());
  size_t raw_total = 0;
  for (auto &u : st.raw_units) raw_total += u.size();
  auto t0 = Clock::now();
  for (size_t i = 0; i < st.raw_units.size(); i++) codec.compress(st.raw_units[i].data(), st.raw_units[i].size(), comp[i]);
  auto t1 = Clock::now();
  // pack into one arena (as a RAM tier / file would be)
  std::vector<uint64_t> offs(comp.size() + 1);
  std::string arena;
  size_t comp_total = 0;
  for (size_t i = 0; i < comp.size(); i++) { offs[i] = comp_total; comp_total += comp[i].size(); }
  offs[comp.size()] = comp_total;
  arena.reserve(comp_total);
  for (auto &x : comp) arena += x;
  std::vector<uint32_t> raw_len(comp.size());
  for (size_t i = 0; i < comp.size(); i++) raw_len[i] = (uint32_t)st.raw_units[i].size();
  comp.clear(); comp.shrink_to_fit();
  // verify every unit
  std::vector<char> buf(1 << 20);
  for (size_t i = 0; i < raw_len.size(); i++) {
    codec.decompress(arena.data() + offs[i], offs[i + 1] - offs[i], buf.data(), raw_len[i], raw_len[i]);
    if (memcmp(buf.data(), st.raw_units[i].data(), raw_len[i]) != 0) { fprintf(stderr, "MISMATCH %s\n", codec.name.c_str()); exit(1); }
  }
  // random single-record restores
  std::vector<double> lat; lat.reserve(g_queries.size());
  for (uint32_t q : g_queries) {
    auto a = Clock::now();
    uint32_t u = st.unit_of[q];
    size_t need = raw_len[u];
    if (st.blocks) {
      // need bytes up to the end of the record (for partial decoders): read header after a small decode
      // header is at the block start; decoders that cannot stop early decode everything anyway
      need = raw_len[u];
    }
    if (codec.inplace) {
      consume(q, arena.data() + offs[u], raw_len[u]);
    } else {
      codec.decompress(arena.data() + offs[u], offs[u + 1] - offs[u], buf.data(), raw_len[u], need);
      consume(q, buf.data(), raw_len[u]);
    }
    auto b = Clock::now();
    lat.push_back(std::chrono::duration<double, std::micro>(b - a).count());
  }
  std::sort(lat.begin(), lat.end());
  double mean = 0; for (double x : lat) mean += x; mean /= (double)lat.size();
  Result r;
  if (g_cold) {
    std::vector<double> cl; cl.reserve(g_cold_queries);
    for (size_t k = 0; k < g_cold_queries && k < g_queries.size(); k++) {
      uint32_t q = g_queries[k];
      uint32_t u = st.unit_of[q];
      flush_range(arena.data() + offs[u], offs[u + 1] - offs[u]);
      flush_range(buf.data(), raw_len[u]);
      codec.flush_state();
      _mm_mfence();
      auto a = Clock::now();
      if (codec.inplace) {
        consume(q, arena.data() + offs[u], raw_len[u]);
      } else {
        codec.decompress(arena.data() + offs[u], offs[u + 1] - offs[u], buf.data(), raw_len[u], raw_len[u]);
        consume(q, buf.data(), raw_len[u]);
      }
      auto b = Clock::now();
      cl.push_back(std::chrono::duration<double, std::micro>(b - a).count());
    }
    pctl(cl, r.cold_p50, r.cold_p99);
  }
  r.mem_c = codec.mem_c; r.mem_d = codec.mem_d;
  r.disk_bpr = (double)comp_total / (double)nrec;
  r.ratio = (double)st.raw_record_bytes / (double)comp_total;
  r.comp_mbs = (double)raw_total / 1e6 / secs(t0, t1);
  r.comp_krs = (double)nrec / 1e3 / secs(t0, t1);
  r.p50 = lat[lat.size() / 2]; r.p99 = lat[(size_t)(0.99 * (double)(lat.size() - 1))]; r.mean = mean;
  r.mem = codec.mem;
  return r;
}

// partial-decode aware run for blocks with lz4: need = offset of record end within block
static Result run_partial(Store &st, Codec &codec, size_t nrec) {
  std::vector<std::string> comp(st.raw_units.size());
  for (size_t i = 0; i < st.raw_units.size(); i++) codec.compress(st.raw_units[i].data(), st.raw_units[i].size(), comp[i]);
  size_t comp_total = 0;
  for (auto &x : comp) comp_total += x.size();
  std::vector<char> buf(1 << 20);
  std::vector<double> lat; lat.reserve(g_queries.size());
  volatile size_t sink = 0;
  for (uint32_t q : g_queries) {
    uint32_t u = st.unit_of[q], slot = st.slot_of[q];
    // the RAM index can keep the record end offset; here we take it from the raw block (not timed)
    const std::string &rb = st.raw_units[u];
    uint16_t n; memcpy(&n, rb.data(), 2);
    uint16_t end; memcpy(&end, rb.data() + 2 + 2 * (slot + 1), 2);
    size_t need = 2 + 2 * (size_t)(n + 1) + end;
    auto a = Clock::now();
    codec.decompress(comp[u].data(), comp[u].size(), buf.data(), rb.size(), need);
    uint16_t o0; memcpy(&o0, buf.data() + 2 + 2 * slot, 2);
    sink += (size_t)buf[2 + 2 * (n + 1) + o0];
    auto b = Clock::now();
    lat.push_back(std::chrono::duration<double, std::micro>(b - a).count());
  }
  std::sort(lat.begin(), lat.end());
  double mean = 0; for (double x : lat) mean += x; mean /= (double)lat.size();
  Result r{};
  if (g_cold) {
    std::vector<double> cl;
    for (size_t k = 0; k < g_cold_queries && k < g_queries.size(); k++) {
      uint32_t q = g_queries[k];
      uint32_t u = st.unit_of[q], slot = st.slot_of[q];
      const std::string &rb = st.raw_units[u];
      uint16_t n; memcpy(&n, rb.data(), 2);
      uint16_t end; memcpy(&end, rb.data() + 2 + 2 * (slot + 1), 2);
      size_t need = 2 + 2 * (size_t)(n + 1) + end;
      flush_range(comp[u].data(), comp[u].size());
      flush_range(buf.data(), rb.size());
      codec.flush_state();
      _mm_mfence();
      auto a = Clock::now();
      codec.decompress(comp[u].data(), comp[u].size(), buf.data(), rb.size(), need);
      uint16_t o0; memcpy(&o0, buf.data() + 2 + 2 * slot, 2);
      sink += (size_t)buf[2 + 2 * (n + 1) + o0];
      auto b = Clock::now();
      cl.push_back(std::chrono::duration<double, std::micro>(b - a).count());
    }
    pctl(cl, r.cold_p50, r.cold_p99);
  }
  r.mem_c = codec.mem_c; r.mem_d = codec.mem_d;
  r.disk_bpr = (double)comp_total / (double)nrec;
  r.ratio = (double)st.raw_record_bytes / (double)comp_total;
  r.p50 = lat[lat.size() / 2]; r.p99 = lat[(size_t)(0.99 * (double)(lat.size() - 1))]; r.mean = mean;
  r.mem = codec.mem;
  return r;
}

static void print_header() {
  printf("| format | unit | codec | raw B/rec | stored B/rec | ratio vs raw | comp MB/s | comp krec/s | warm p50 us | warm p99 us | cold p50 us | cold p99 us | DDict KiB | CDict KiB |\n");
  printf("|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|\n");
  fflush(stdout);
}
static void print_row(const std::string &fmt, const std::string &unit, const std::string &codec, double raw_bpr,
                      const Result &r) {
  printf("| %s | %s | %s | %.1f | %.1f | %.2f | %.0f | %.0f | %.2f | %.2f | %.2f | %.2f | %.0f | %.0f |\n", fmt.c_str(),
         unit.c_str(), codec.c_str(), raw_bpr, r.disk_bpr, r.ratio, r.comp_mbs, r.comp_krs, r.p50, r.p99, r.cold_p50,
         r.cold_p99, (double)r.mem_d / 1024.0, (double)r.mem_c / 1024.0);
  fflush(stdout);
}

int main(int argc, char **argv) {
  if (argc < 6) { fprintf(stderr, "usage\n"); return 1; }
  auto recs_all = load_recs(argv[1]);
  auto tl_all = load_blobs(argv[2]);
  auto tlabs_all = load_blobs(argv[3]);
  size_t ntrain = (size_t)atoll(argv[4]);
  std::string what = argv[5];
  Ctx ctx;
  {
    const std::string &p0 = [&]() -> const std::string & {
      for (auto &r : recs_all) if (r.local_kind && r.local_path.find("/temp/") == std::string::npos) return r.local_path;
      static std::string e; return e;
    }();
    auto pos = p0.find('/', strlen("/var/lib/telegram-bot-api/"));
    ctx.files_dir = p0.substr(0, pos + 1);
    ctx.temp_dir = "/var/lib/telegram-bot-api/temp/";
  }
  std::vector<Rec> recs(recs_all.begin() + (long)ntrain, recs_all.end());
  std::vector<Rec> train(recs_all.begin(), recs_all.begin() + (long)ntrain);
  std::vector<std::string> tl(tl_all.begin() + (long)ntrain, tl_all.end()), tl_train(tl_all.begin(), tl_all.begin() + (long)ntrain);
  std::vector<std::string> tlabs(tlabs_all.begin() + (long)ntrain, tlabs_all.end()),
      tlabs_train(tlabs_all.begin(), tlabs_all.begin() + (long)ntrain);
  std::string order = argc > 6 ? argv[6] : "seq";
  if (argc > 7) g_cold = atoi(argv[7]) != 0;
  if (order == "shuf") {  // spill order unrelated to registration order (sensitivity run)
    std::vector<size_t> perm(recs.size());
    std::iota(perm.begin(), perm.end(), 0);
    std::shuffle(perm.begin(), perm.end(), std::mt19937_64(99));
    std::vector<Rec> r2; std::vector<std::string> t2, a2;
    for (size_t i : perm) { r2.push_back(recs[i]); t2.push_back(tl[i]); a2.push_back(tlabs[i]); }
    recs.swap(r2); tl.swap(t2); tlabs.swap(a2);
  }
  if (order.rfind("partial:", 0) == 0) {  // critique: fraction F of records re-spilled out of registration order
    double F = atof(order.c_str() + 8);
    std::mt19937_64 rg(7);
    std::vector<size_t> moved, stay;
    for (size_t i = 0; i < recs.size(); i++) ((double)(rg() % 1000000) / 1e6 < F ? moved : stay).push_back(i);
    std::shuffle(moved.begin(), moved.end(), rg);
    // displaced records are appended in random order after the in-order ones (re-spill/compaction into the open block)
    std::vector<size_t> perm = stay; perm.insert(perm.end(), moved.begin(), moved.end());
    std::vector<Rec> r2; std::vector<std::string> t2, a2;
    for (size_t i : perm) { r2.push_back(recs[i]); t2.push_back(tl[i]); a2.push_back(tlabs[i]); }
    recs.swap(r2); tl.swap(t2); tlabs.swap(a2);
  }
  fprintf(stderr, "order %s, cold runs %d\n", order.c_str(), (int)g_cold);
  std::vector<std::string> c1, c1_train;
  for (auto &r : recs) { std::string e; encode(r, ctx, nullptr, e); c1.push_back(std::move(e)); }
  for (auto &r : train) { std::string e; encode(r, ctx, nullptr, e); c1_train.push_back(std::move(e)); }
  // C2 training samples: block-mode encodings with reference to the previous record
  std::vector<std::string> c2_train;
  for (size_t i = 0; i < train.size(); i++) {
    std::string e; Rec dummy; dummy.file_id = 0;
    encode(train[i], ctx, i ? &train[i - 1] : &dummy, e, i % 16 != 0);
    c2_train.push_back(std::move(e));
  }
  const size_t N = recs.size();
  // verify C1 round trip on all records + time decode
  {
    size_t bad = 0;
    for (size_t i = 0; i < N; i++) {
      Rec r; r.file_id = recs[i].file_id;
      decode((const uint8_t *)c1[i].data(), ctx, nullptr, false, r);
      if (!rec_equal(r, recs[i])) bad++;
    }
    std::mt19937_64 g(11);
    std::vector<double> lat;
    for (int k = 0; k < 200000; k++) {
      size_t i = g() % N;
      auto a = Clock::now();
      Rec r; r.file_id = recs[i].file_id;
      decode((const uint8_t *)c1[i].data(), ctx, nullptr, false, r);
      auto b = Clock::now();
      lat.push_back(std::chrono::duration<double, std::nano>(b - a).count());
    }
    std::sort(lat.begin(), lat.end());
    size_t tot = 0, tl_tot = 0, tla_tot = 0;
    for (auto &x : c1) tot += x.size();
    for (auto &x : tl) tl_tot += x.size();
    for (auto &x : tlabs) tla_tot += x.size();
    fprintf(stderr, "eval records %zu; TL(abs) %.1f B/rec, TL(rel) %.1f B/rec, C1 %.1f B/rec; C1 round-trip failures %zu; "
            "C1 decode into fields p50 %.0f ns p99 %.0f ns\n", N, (double)tla_tot / (double)N, (double)tl_tot / (double)N,
            (double)tot / (double)N, bad, lat[lat.size() / 2], lat[(size_t)(0.99 * (double)(lat.size() - 1))]);
  }
  std::mt19937_64 g(12345);
  for (int k = 0; k < 100000; k++) g_queries.push_back((uint32_t)(g() % N));

  auto consume_bytes = [&](const Store &st) {
    return [&st](uint32_t q, const char *buf, size_t) {
      static volatile size_t sink;
      if (st.blocks) {
        uint16_t n; memcpy(&n, buf, 2);
        uint16_t o0, o1; memcpy(&o0, buf + 2 + 2 * st.slot_of[q], 2); memcpy(&o1, buf + 2 + 2 * (st.slot_of[q] + 1), 2);
        const char *rec = buf + 2 + 2 * (n + 1) + o0;
        thread_local std::string out; out.assign(rec, o1 - o0);  // record bytes handed to the parser
        sink += out.size();
      } else {
        thread_local std::string out; out.assign(buf, 1); sink += out.size();
      }
    };
  };

  struct FmtSet { std::string name; const std::vector<std::string> *recs, *train; };
  std::vector<FmtSet> fmts;
  if (what == "main" || what == "all") { fmts.push_back({"TL", &tl, &tl_train}); fmts.push_back({"C1", &c1, &c1_train}); }
  if (what == "abs") fmts.push_back({"TLabs", &tlabs, &tlabs_train});
  if (what == "tl") fmts.push_back({"TL", &tl, &tl_train});
  if (what == "c1") fmts.push_back({"C1", &c1, &c1_train});

  std::vector<size_t> units = {0, 4096, 16384, 65536};
  std::vector<size_t> dict_sizes = {4096, 8192, 16384, 32768, 65536, 114688};
  print_header();
  for (auto &f : fmts) {
    std::map<size_t, std::string> dicts;
    auto t0 = Clock::now();
    for (size_t ds : dict_sizes) dicts[ds] = train_dict(*f.train, ds);
    auto t1 = Clock::now();
    fprintf(stderr, "%s: trained %zu dictionaries in %.1f s (sizes:", f.name.c_str(), dict_sizes.size(), secs(t0, t1));
    for (auto &kv : dicts) fprintf(stderr, " %zu", kv.second.size());
    fprintf(stderr, ")\n");
    for (size_t B : units) {
      Store st = make_blocks(*f.recs, B);
      double raw_bpr = (double)st.raw_record_bytes / (double)N;
      std::string unit = B ? std::to_string(B / 1024) + "K" : "record";
      auto cons = consume_bytes(st);
      std::vector<std::unique_ptr<Codec>> codecs;
      codecs.emplace_back(new InplaceC());
      codecs.emplace_back(new NoneC());
      codecs.emplace_back(new Lz4C(false));
      codecs.emplace_back(new Lz4HcC(9, false));
      for (int l : {1, 3, 9, 19}) {
        if (l == 19 && f.name == "TLabs") continue;
        codecs.emplace_back(new ZstdC(l, nullptr, false));
      }
      for (size_t ds : dict_sizes) codecs.emplace_back(new ZstdC(3, &dicts[ds], false));
      codecs.emplace_back(new ZstdC(1, &dicts[65536], false));
      codecs.emplace_back(new ZstdC(19, &dicts[65536], false));
      codecs.emplace_back(new ZstdC(3, &dicts[65536], true));
      codecs.emplace_back(new ZstdC(3, nullptr, true));
      codecs.emplace_back(new Lz4DictC(dicts[65536], false));
      for (auto &c : codecs) {
        if (f.name == "TLabs" && c->name.find("dict") != std::string::npos && c->name.find("dict64K") == std::string::npos) continue;
        Result r = run(st, *c, N, cons);
        print_row(f.name, unit, c->name, raw_bpr, r);
      }
      if (B) {  // LZ4 partial block decode (stop at the end of the wanted record)
        Lz4C lp(true);
        Result r = run_partial(st, lp, N);
        print_row(f.name, unit, lp.name, raw_bpr, r);
        Lz4HcC hp(9, true);
        r = run_partial(st, hp, N);
        print_row(f.name, unit, hp.name, raw_bpr, r);
        Lz4DictC dp(dicts[65536], true);
        r = run_partial(st, dp, N);
        print_row(f.name, unit, dp.name, raw_bpr, r);
      }
    }
  }
  if (what == "c2" || what == "all") {
    std::map<size_t, std::string> dicts;
    for (size_t ds : {16384, 65536}) dicts[ds] = train_dict(c2_train, ds);
    for (size_t B : {4096, 16384, 65536}) {
      Store st = make_c2_blocks(recs, ctx, B);
      double raw_bpr = (double)st.raw_record_bytes / (double)N;
      // verify every record through random-access decode
      size_t bad = 0;
      for (size_t q = 0; q < N; q++) {
        Rec r;
        c2_get(st.raw_units[st.unit_of[q]].data(), st.slot_of[q], recs[q].file_id, ctx, r);
        if (!rec_equal(r, recs[q])) bad++;
      }
      fprintf(stderr, "C2 %zuK: %zu blocks, raw %.1f B/rec (+%.1f B/rec block header), random-access decode failures %zu\n",
              B / 1024, st.raw_units.size(), raw_bpr,
              (double)(st.raw_units.size() * 2 + 2 * (N + st.raw_units.size())) / (double)N, bad);
      std::string unit = std::to_string(B / 1024) + "K";
      auto cons = [&](uint32_t q, const char *buf, size_t) {
        Rec r;
        c2_get(buf, st.slot_of[q], recs[q].file_id, ctx, r);
        static volatile size_t sink; sink += r.size;
      };
      std::vector<std::unique_ptr<Codec>> codecs;
      codecs.emplace_back(new InplaceC());
      codecs.emplace_back(new NoneC());
      codecs.emplace_back(new Lz4C(false));
      codecs.emplace_back(new Lz4HcC(9, false));
      for (int l : {1, 3, 9, 19}) codecs.emplace_back(new ZstdC(l, nullptr, false));
      codecs.emplace_back(new ZstdC(3, &dicts[16384], false));
      codecs.emplace_back(new ZstdC(3, &dicts[65536], false));
      codecs.emplace_back(new Lz4DictC(dicts[65536], false));
      for (auto &c : codecs) {
        Result r = run(st, *c, N, cons);
        print_row("C2(+decode)", unit, c->name, raw_bpr, r);
      }
    }
  }
  if (what == "ablate") {
    struct V { const char *name; int opt; };
    std::vector<V> vs = {{"all tricks", O_ALL},
                         {"- same-remote ref", O_ALL & ~O_SAME_REMOTE},
                         {"- same-owner ref", O_ALL & ~O_SAME_OWNER},
                         {"- canonical remote_name", O_ALL & ~O_CANON_NAME},
                         {"- path tokens (prefix once, file_N)", O_ALL & ~O_PATH_TOKENS},
                         {"- FileId delta (absolute varint)", O_ALL & ~O_FILEID_DELTA},
                         {"varints+flags only", 0}};
    printf("| variant | C1 per-record B/rec | C2 4K raw B/rec (records only) | C2 4K stored, none | C2 4K stored, lz4 | C2 4K stored, zstd-3 |\n|---|---:|---:|---:|---:|---:|\n");
    g_cold = false;
    for (auto &v : vs) {
      g_opt = v.opt;
      size_t c1tot = 0, bad = 0;
      for (auto &r : recs) {
        std::string e; encode(r, ctx, nullptr, e); c1tot += e.size();
        Rec d; d.file_id = r.file_id; decode((const uint8_t *)e.data(), ctx, nullptr, false, d);
        if (!rec_equal(d, r)) bad++;
      }
      Store st = make_c2_blocks(recs, ctx, 4096);
      for (size_t q = 0; q < N; q += 7) {
        Rec r; c2_get(st.raw_units[st.unit_of[q]].data(), st.slot_of[q], recs[q].file_id, ctx, r);
        if (!rec_equal(r, recs[q])) bad++;
      }
      auto cons = [&](uint32_t q, const char *buf, size_t) { Rec r; c2_get(buf, st.slot_of[q], recs[q].file_id, ctx, r); };
      NoneC nc; Lz4C lc(false); ZstdC zc(3, nullptr, false);
      Result a = run(st, nc, N, cons), b = run(st, lc, N, cons), c = run(st, zc, N, cons);
      printf("| %s | %.1f | %.1f | %.1f | %.1f | %.1f |\n", v.name, (double)c1tot / (double)N, (double)st.raw_record_bytes / (double)N,
             a.disk_bpr, b.disk_bpr, c.disk_bpr);
      fflush(stdout);
      if (bad) fprintf(stderr, "ablate %s: %zu round-trip failures\n", v.name, bad);
    }
    g_opt = O_ALL;
  }
  if (what == "paths") {
    // coding of local paths only (records with a local location, in spill order)
    Store st = make_c2_blocks(recs, ctx, 4096);
    auto vlen = [](uint64_t v) { size_t n = 1; while (v >= 0x80) { v >>= 7; n++; } return n; };
    size_t cnt = 0, abs_b = 0, rel_b = 0, fc_b = 0, fcblk_b = 0, tok_b = 0;
    std::string prev, prev_blk; uint32_t prev_unit = UINT32_MAX;
    for (size_t i = 0; i < N; i++) {
      const Rec &r = recs[i];
      if (!r.local_kind) continue;
      cnt++;
      const std::string &p = r.local_path;
      abs_b += vlen(p.size()) + p.size();
      std::string rel = p;
      if (p.compare(0, ctx.files_dir.size(), ctx.files_dir) == 0) rel = p.substr(ctx.files_dir.size());
      else if (p.compare(0, ctx.temp_dir.size(), ctx.temp_dir) == 0) rel = p.substr(ctx.temp_dir.size());
      rel_b += 1 + vlen(rel.size()) + rel.size();  // 1 byte: which prefix
      auto fc = [&](const std::string &a) {
        size_t k = 0; while (k < a.size() && k < p.size() && a[k] == p[k]) k++;
        return vlen(k) + vlen(p.size() - k) + (p.size() - k);
      };
      fc_b += fc(prev); prev = p;
      if (st.unit_of[i] != prev_unit) { prev_blk.clear(); prev_unit = st.unit_of[i]; }
      fcblk_b += fc(prev_blk); prev_blk = p;
      std::string e1, e2; Rec t = r; t.local_kind = 0; t.local_path.clear(); t.mtime_nsec = 0;
      encode(r, ctx, nullptr, e1); encode(t, ctx, nullptr, e2);
      tok_b += e1.size() - e2.size() - 8;  // C1 local part without the 8-byte mtime
    }
    printf("| path coding (records with a local location: %zu of %zu) | bytes per path |\n|---|---:|\n", cnt, N);
    printf("| absolute literal | %.1f |\n| files directory prefix stored once (1-byte prefix id + rest) | %.1f |\n", (double)abs_b / (double)cnt, (double)rel_b / (double)cnt);
    printf("| front coding vs previous local path (whole stream) | %.1f |\n| front coding vs previous local path, reset per 4 KiB block | %.1f |\n", (double)fc_b / (double)cnt, (double)fcblk_b / (double)cnt);
    printf("| C1 tokens (mode byte + varint file number / prefix-relative rest) | %.1f |\n", (double)tok_b / (double)cnt);
  }
  if (what == "budget") {
    // where the bytes of a C1 record go
    auto vlen = [](uint64_t v) { size_t n = 1; while (v >= 0x80) { v >>= 7; n++; } return n; };
    double tot = 0, remote = 0, rnd = 0, name = 0, local = 0, mtime = 0, owner = 0, size = 0, other = 0;
    size_t n_remote = 0;
    for (auto &r : recs) {
      std::string e; encode(r, ctx, nullptr, e);
      double t = (double)e.size(); tot += t;
      double rm = 0;
      if (r.remote_kind == RK_Common || r.remote_kind == RK_PhotoThumb) { rm = (double)(vlen(r.file_reference.size()) + r.file_reference.size() + 16); rnd += (double)r.file_reference.size() + 16; n_remote++; }
      else if (r.remote_kind == RK_DialogSmall || r.remote_kind == RK_DialogBig) {
        std::string tmp; Out o{tmp}; o.zz(r.access_hash); put_dialog(o, r.src_dialog_id);
        rm = (double)(vlen(r.file_reference.size()) + r.file_reference.size() + 16 + tmp.size()); rnd += (double)r.file_reference.size() + 16; n_remote++;
      }
      remote += rm;
      std::string e2; Rec x = r; x.remote_name.clear(); encode(x, ctx, nullptr, e2); name += (double)(e.size() - e2.size()) + 1;
      if (r.local_kind) {
        std::string e3; Rec y = r; y.local_kind = 0; y.local_path.clear(); y.mtime_nsec = 0; encode(y, ctx, nullptr, e3);
        local += (double)(e.size() - e3.size()) - 8; mtime += 8;
      }
      if (r.owner_dialog_id) { std::string tmp; Out o{tmp}; put_dialog(o, r.owner_dialog_id); owner += (double)tmp.size(); }
      size += (double)vlen((uint64_t)((r.size == 0 && r.expected_size != 0) ? r.expected_size : r.size));
    }
    other = tot - remote - name - local - mtime - owner - size;
    double n = (double)N;
    printf("| C1 field group | B/rec (avg over all records) | share |\n|---|---:|---:|\n");
    auto row = [&](const char *k, double v) { printf("| %s | %.1f | %.0f%% |\n", k, v / n, 100 * v / tot); };
    row("remote identity (file_reference + id + access_hash [+ dialog source])", remote);
    row("  of it fixed-width high-entropy bytes (file_reference, id, access_hash)", rnd);
    row("remote_name (mode byte + literal when not canonical)", name);
    row("local path tokens", local);
    row("local mtime_nsec (raw 8 bytes)", mtime);
    row("owner_dialog_id (varint)", owner);
    row("size (varint)", size);
    row("flags, type/dc, generate, url, extra FileIds", other);
    row("total", tot);
    fprintf(stderr, "records with a full remote location: %zu of %zu\n", n_remote, N);
    // C2 reference statistics
    Store st = make_c2_blocks(recs, ctx, 4096);
    size_t same_r = 0, same_o = 0, ids = 0;
    for (size_t i = 1; i < N; i++) {
      if (st.unit_of[i] != st.unit_of[i - 1]) continue;
      same_r += same_remote(recs[i], recs[i - 1]);
      same_o += recs[i].owner_dialog_id && recs[i].owner_dialog_id == recs[i - 1].owner_dialog_id;
    }
    for (auto &r : recs) ids += !r.extra_ids.empty();
    printf("\nC2 4K: records sharing the remote identity of the previous record in the block: %.1f%%; same owner: %.1f%%; with extra FileIds: %.2f%%\n",
           100.0 * (double)same_r / n, 100.0 * (double)same_o / n, 100.0 * (double)ids / n);
  }
  // context memory
  {
    ZSTD_CCtx *c = ZSTD_createCCtx();
    ZSTD_DCtx *d = ZSTD_createDCtx();
    std::string src(65536, 'a'), dst(ZSTD_compressBound(65536), 0);
    for (int l : {1, 3, 9, 19}) {
      ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, l);
      ZSTD_compress2(c, &dst[0], dst.size(), src.data(), src.size());
      fprintf(stderr, "ZSTD_CCtx after 64KiB at level %d: %zu KiB; estimate for 64 KiB input: %zu KiB\n", l,
              ZSTD_sizeof_CCtx(c) / 1024, ZSTD_estimateCCtxSize_usingCParams(ZSTD_getCParams(l, 65536, 0)) / 1024);
    }
    size_t r = ZSTD_decompressDCtx(d, &src[0], src.size(), dst.data(), ZSTD_compressBound(0) + 0 + 0);
    (void)r;
    fprintf(stderr, "ZSTD_DCtx: %zu KiB; LZ4 state %d B; LZ4HC state %d B\n", ZSTD_sizeof_DCtx(d) / 1024, LZ4_sizeofState(),
            LZ4_sizeofStateHC());
    ZSTD_freeCCtx(c); ZSTD_freeDCtx(d);
  }
  return 0;
}

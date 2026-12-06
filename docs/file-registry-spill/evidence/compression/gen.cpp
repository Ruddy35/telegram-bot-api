// Synthetic FileNode population generator (ESTIMATED distributions, see REPORT.md).
// usage: gen <out fields.bin> <count> <seed> [mixed|media|randid]
#include "rec.h"
#include <cmath>
#include <map>

static std::mt19937_64 rng;
static uint64_t r64() { return rng(); }
static double uni() { return (double)(rng() >> 11) * (1.0 / 9007199254740992.0); }
static int64_t irange(int64_t a, int64_t b) { return a + (int64_t)(uni() * (double)(b - a + 1)); }
static int64_t logu(double a, double b) { return (int64_t)std::exp(std::log(a) + uni() * (std::log(b) - std::log(a))); }
static bool p(double x) { return uni() < x; }

static std::string mode = "mixed";
static double now_sec = 1732752000.0;  // 2024-11-28
static const char *files_dir = "/var/lib/telegram-bot-api/";
static std::string token_dir;
static uint32_t next_file_id = 1;
static uint32_t perm_file_id = 1;
static std::map<int64_t, uint32_t> msg_ids;  // per chat message counter

static const char *words[] = {"report", "invoice", "photo", "scan", "document", "contract", "resume", "presentation",
                              "summary", "notes", "budget", "plan", "draft", "final", "image", "video", "music",
                              "track", "lesson", "homework", "order", "receipt", "ticket", "passport", "export",
                              "backup", "data", "list", "price", "catalog", "menu", "schedule", "form", "letter",
                              "statement", "project", "design", "logo", "banner", "story", "chapter", "book"};
static const char *w() { return words[irange(0, sizeof(words) / sizeof(words[0]) - 1)]; }

static int dc() {
  double x = uni();
  return x < 0.40 ? 2 : x < 0.70 ? 4 : x < 0.85 ? 1 : x < 0.98 ? 5 : 3;
}
// Telegram media ids: high 32 bits grow slowly with time, low 32 bits random (ESTIMATE; "randid" mode = fully random)
static int64_t media_id(bool old) {
  if (mode == "randid") return (int64_t)(r64() & 0x7fffffffffffffffULL);
  double t = old ? now_sec - uni() * 3 * 365 * 86400.0 : now_sec - uni() * 600;
  uint64_t hi = (uint64_t)(1252000000.0 + (t - 1732752000.0) * 0.5);
  return (int64_t)((hi << 32) | (r64() & 0xffffffffULL));
}
static std::string file_ref(int64_t chat) {
  // 29 bytes: version byte, 4 bytes message-related counter, 24 random bytes (ESTIMATE)
  std::string s(29, '\0');
  s[0] = p(0.9) ? 2 : 1;
  uint32_t m = ++msg_ids[chat];
  memcpy(&s[1], &m, 4);
  for (int i = 5; i < 29; i += 8) {
    uint64_t x = r64();
    memcpy(&s[i], &x, std::min(8, 29 - i));
  }
  return s;
}
// chats: Zipf-like popularity; 70% private chats (user ids), 30% groups/channels (-100...)
static std::vector<int64_t> chats;
static int64_t pick_chat() {
  size_t n = chats.size();
  size_t k = (size_t)(std::pow(uni(), 2.5) * (double)n);
  if (k >= n) k = n - 1;
  return chats[k];
}
static std::string ext_of_type(int32_t ft) {
  switch (ft) {
    case FT_Photo: case FT_ProfilePhoto: case FT_Thumbnail: return "jpg";
    case FT_Video: case FT_Animation: case FT_VideoNote: return "mp4";
    case FT_VoiceNote: return "oga";
    case FT_Sticker: return "webp";
    case FT_Audio: return "mp3";
    default: return "pdf";
  }
}
static const char *type_dir(int32_t ft) {
  switch (ft) {
    case FT_Thumbnail: return "thumbnails";
    case FT_ProfilePhoto: return "profile_photos";
    case FT_Photo: return "photos";
    case FT_VoiceNote: return "voice";
    case FT_Video: return "videos";
    case FT_Document: return "documents";
    case FT_Sticker: return "stickers";
    case FT_Audio: return "music";
    case FT_Animation: return "animations";
    case FT_VideoNote: return "video_notes";
    default: return "documents";
  }
}
static std::string ext_of_name(const std::string &n) {
  auto pos = n.rfind('.');
  return pos == std::string::npos ? std::string() : n.substr(pos + 1);
}
static std::vector<Rec> out;

static uint32_t new_file_id() {
  double x = uni();
  uint32_t gap = x < 0.85 ? 1 : x < 0.95 ? 2 : (uint32_t)irange(3, 10);
  next_file_id += gap;
  return next_file_id;
}
static void finish(Rec &r) {
  r.file_id = new_file_id();
  if (p(0.03)) r.extra_ids.push_back(r.file_id + (uint32_t)irange(1, 2000));
  if (p(0.005)) r.extra_ids.push_back(r.file_id + (uint32_t)irange(1, 200000));
  // downloaded via getFile / uploaded: full local location under the per-bot files directory
  if (r.remote_kind != RK_DialogSmall && r.remote_kind != RK_DialogBig && r.local_kind == 0 && p(0.12)) {
    r.local_kind = 1;
    r.local_file_type = r.file_type;
    std::string e = ext_of_name(r.remote_name);
    if (e.empty()) e = ext_of_type(r.file_type);
    r.local_path = std::string(files_dir) + token_dir + "/" + type_dir(r.file_type) + "/file_" +
                   std::to_string(perm_file_id++) + "." + e;
    r.mtime_nsec = (uint64_t)((now_sec - uni() * 86400 * 30) * 1e9) + (uint64_t)irange(0, 999999999);
  }
  out.push_back(r);
}
static std::string uid_str(int64_t id) { return std::to_string((uint64_t)id); }

static void photo_event() {
  int64_t chat = pick_chat();
  int64_t id = media_id(p(0.1));
  int64_t ah = (int64_t)r64();
  int d = dc();
  std::string ref = file_ref(chat);
  struct S { char t; int64_t lo, hi; };
  std::vector<S> sizes = {{'s', 800, 3000}, {'m', 8000, 30000}, {'x', 30000, 150000}, {'y', 70000, 300000}};
  if (p(0.25)) sizes.push_back({'w', 200000, 1500000});
  for (auto &s : sizes) {
    Rec r;
    r.remote_kind = RK_PhotoThumb; r.file_type = FT_Photo; r.dc_id = d; r.file_reference = ref; r.id = id;
    r.access_hash = ah; r.thumb_type = s.t; r.owner_dialog_id = chat; r.size = irange(s.lo, s.hi);
    r.remote_name = uid_str(id) + "_" + std::to_string((int)s.t) + ".jpg";
    finish(r);
  }
}
static void thumb_for(const Rec &doc, const char *fmt) {
  Rec r;
  r.remote_kind = RK_PhotoThumb; r.file_type = FT_Thumbnail; r.dc_id = doc.dc_id; r.file_reference = doc.file_reference;
  r.id = doc.id; r.access_hash = doc.access_hash; r.thumb_type = 'm'; r.owner_dialog_id = doc.owner_dialog_id;
  r.size = irange(3000, 25000);
  r.remote_name = uid_str(doc.id) + "_" + std::to_string((int)'m') + "." + fmt;
  finish(r);
}
static std::string doc_name(int64_t id) {
  int k = (int)irange(0, 11);
  char b[160];
  int Y = (int)irange(2019, 2024), M = (int)irange(1, 12), D = (int)irange(1, 28), h = (int)irange(0, 23),
      m = (int)irange(0, 59), s = (int)irange(0, 59);
  switch (k) {
    case 0: snprintf(b, sizeof b, "IMG_%04d%02d%02d_%02d%02d%02d.jpg", Y, M, D, h, m, s); break;
    case 1: snprintf(b, sizeof b, "Screenshot_%04d%02d%02d-%02d%02d%02d.png", Y, M, D, h, m, s); break;
    case 2: snprintf(b, sizeof b, "%s_%d.pdf", w(), (int)irange(1, 99999)); break;
    case 3: snprintf(b, sizeof b, "%s.pdf", w()); break;
    case 4: snprintf(b, sizeof b, "%s_%s_%d.docx", w(), w(), Y); break;
    case 5: snprintf(b, sizeof b, "photo_%04d-%02d-%02d_%02d-%02d-%02d.jpg", Y, M, D, h, m, s); break;
    case 6: snprintf(b, sizeof b, "%s.xlsx", w()); break;
    case 7: snprintf(b, sizeof b, "%s_%d.zip", w(), (int)irange(1, 999)); break;
    case 8: snprintf(b, sizeof b, "%s %s %d.pdf", w(), w(), (int)irange(1, 500)); break;
    case 9: snprintf(b, sizeof b, "%s.txt", w()); break;
    case 10: snprintf(b, sizeof b, "%s.%s", uid_str(id).c_str(), p(0.5) ? "pdf" : "jpg"); break;
    default: snprintf(b, sizeof b, "export_%04d-%02d-%02d.csv", Y, M, D); break;
  }
  return b;
}
static Rec common(int32_t ft, int64_t lo, int64_t hi, bool old) {
  Rec r;
  int64_t chat = pick_chat();
  r.remote_kind = RK_Common; r.file_type = ft; r.dc_id = dc(); r.file_reference = file_ref(chat);
  r.id = media_id(old); r.access_hash = (int64_t)r64(); r.owner_dialog_id = chat; r.size = logu((double)lo, (double)hi);
  return r;
}
static void doc_event() {
  Rec r = common(FT_Document, 2000, 50000000, p(0.1));
  r.remote_name = doc_name(r.id);
  Rec copy = r;
  finish(r);
  if (p(0.4)) thumb_for(copy, "jpg");
}
static void video_event() {
  Rec r = common(FT_Video, 200000, 200000000, p(0.15));
  char b[64];
  if (p(0.3)) {
    snprintf(b, sizeof b, "VID_%04d%02d%02d_%02d%02d%02d.mp4", (int)irange(2019, 2024), (int)irange(1, 12),
             (int)irange(1, 28), (int)irange(0, 23), (int)irange(0, 59), (int)irange(0, 59));
    r.remote_name = b;
  } else {
    r.remote_name = uid_str(r.id) + ".mp4";
  }
  Rec copy = r;
  finish(r);
  thumb_for(copy, "jpg");
}
static void sticker_event() {
  Rec r = common(FT_Sticker, 8000, 64000, p(0.6));
  double x = uni();
  r.remote_name = x < 0.6 ? "sticker.webp" : x < 0.85 ? "AnimatedSticker.tgs" : "sticker.webm";
  Rec copy = r;
  finish(r);
  if (p(0.7)) thumb_for(copy, "webp");
}
static void voice_event() {
  Rec r = common(FT_VoiceNote, 4000, 600000, false);
  r.remote_name = uid_str(r.id) + ".oga";
  finish(r);
}
static void animation_event() {
  Rec r = common(FT_Animation, 40000, 6000000, p(0.5));
  r.remote_name = p(0.6) ? uid_str(r.id) + ".mp4" : (p(0.5) ? std::string("giphy.mp4") : std::string(w()) + ".mp4");
  Rec copy = r;
  finish(r);
  thumb_for(copy, "jpg");
}
static void audio_event() {
  Rec r = common(FT_Audio, 1000000, 15000000, p(0.3));
  r.remote_name = std::string(w()) + " - " + w() + " " + w() + ".mp3";
  Rec copy = r;
  finish(r);
  if (p(0.4)) thumb_for(copy, "jpg");
}
static void video_note_event() {
  Rec r = common(FT_VideoNote, 100000, 3000000, false);
  r.remote_name = uid_str(r.id) + ".mp4";
  Rec copy = r;
  finish(r);
  thumb_for(copy, "jpg");
}
static void profile_event() {
  // TDLib registers small and big profile photo of every user/chat it sees (DialogPhoto.cpp:51-57, 106-110)
  int64_t user = p(0.85) ? irange(100000000, 8000000000LL) : -1000000000000LL - irange(1000000000, 2600000000LL);
  int64_t dah = (int64_t)r64();
  int64_t pid = media_id(p(0.7));
  int d = dc();
  for (int big = 0; big < 2; big++) {
    Rec r;
    r.remote_kind = big ? RK_DialogBig : RK_DialogSmall; r.file_type = FT_ProfilePhoto; r.dc_id = d; r.id = pid;
    r.access_hash = 0; r.src_dialog_id = user; r.src_dialog_access_hash = user < 0 ? (p(0.5) ? dah : 0) : dah;
    r.owner_dialog_id = 0; r.size = 0;
    r.remote_name = big ? uid_str(pid) + "_1.jpg" : uid_str(pid) + ".jpg";
    finish(r);
  }
}
static void url_upload_event() {
  // bot sends a file by HTTP URL: generate location "#url#" + url_ (FileManager::register_url)
  Rec r;
  int64_t chat = pick_chat();
  char b[200];
  snprintf(b, sizeof b, "https://%s.example.com/media/%s/%llu.%s", w(), w(), (unsigned long long)irange(1, 1LL << 40),
           p(0.6) ? "jpg" : "mp4");
  r.has_generate = true; r.gen_file_type = p(0.6) ? FT_Photo : FT_Video; r.gen_original_path = b;
  r.gen_conversion = "#url#"; r.url = b; r.owner_dialog_id = chat; r.file_type = r.gen_file_type;
  r.expected_size = 0;
  if (p(0.9)) {  // upload finished: remote location known
    r.remote_kind = r.file_type == FT_Photo ? RK_PhotoThumb : RK_Common;
    r.dc_id = dc(); r.file_reference = file_ref(chat); r.id = media_id(false); r.access_hash = (int64_t)r64();
    if (r.remote_kind == RK_PhotoThumb) r.thumb_type = 'y';
    r.size = logu(20000, 20000000);
    r.remote_name = r.remote_kind == RK_PhotoThumb ? uid_str(r.id) + "_121.jpg" : uid_str(r.id) + ".mp4";
  }
  finish(r);
}
static void local_upload_event() {
  // bot uploads a file with multipart/form-data: local location in a temporary directory + remote after upload
  Rec r = common(p(0.5) ? FT_Document : FT_Photo, 5000, 20000000, false);
  if (r.file_type == FT_Photo) { r.remote_kind = RK_PhotoThumb; r.thumb_type = 'y'; r.remote_name = uid_str(r.id) + "_121.jpg"; }
  else r.remote_name = doc_name(r.id);
  char b[200];
  static const char al[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
  std::string rnd;
  for (int i = 0; i < 6; i++) rnd += al[irange(0, 61)];
  snprintf(b, sizeof b, "/var/lib/telegram-bot-api/temp/%s/%s", rnd.c_str(), r.remote_name.c_str());
  r.local_kind = 1; r.local_file_type = r.file_type; r.local_path = b;
  r.mtime_nsec = (uint64_t)(now_sec * 1e9) + (uint64_t)irange(0, 999999999);
  finish(r);
}

int main(int argc, char **argv) {
  if (argc < 4) { fprintf(stderr, "usage: gen out count seed [mixed|media|randid]\n"); return 1; }
  size_t count = (size_t)atoll(argv[2]);
  rng.seed((uint64_t)atoll(argv[3]));
  if (argc > 4) mode = argv[4];
  {
    static const char al[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_";
    token_dir = std::to_string(irange(5000000000LL, 7999999999LL)) + "~";
    for (int i = 0; i < 35; i++) token_dir += al[irange(0, 63)];
  }
  for (int i = 0; i < 50000; i++) {
    chats.push_back(p(0.7) ? irange(100000000, 8000000000LL) : -1000000000000LL - irange(1000000000, 2600000000LL));
  }
  while (out.size() < count) {
    now_sec += uni() * 2;
    double x = uni();
    double prof = mode == "media" ? 0.0 : 0.22;  // share of events (each gives 2 nodes)
    if (x < prof) { profile_event(); continue; }
    x = uni();
    if (x < 0.30) photo_event();
    else if (x < 0.45) doc_event();
    else if (x < 0.53) video_event();
    else if (x < 0.66) sticker_event();
    else if (x < 0.80) voice_event();
    else if (x < 0.86) animation_event();
    else if (x < 0.89) audio_event();
    else if (x < 0.92) video_note_event();
    else if (x < 0.94) url_upload_event();
    else local_upload_event();
  }
  out.resize(count);
  W wr;
  wr.u32((uint32_t)out.size());
  for (auto &r : out) write_rec(wr, r);
  FILE *f = fopen(argv[1], "wb");
  fwrite(wr.s.data(), 1, wr.s.size(), f);
  fclose(f);
  // stats
  std::map<int, size_t> by_type; size_t loc = 0, gen = 0, ref = 0;
  for (auto &r : out) { by_type[r.file_type]++; loc += r.local_kind; gen += r.has_generate; ref += !r.file_reference.empty(); }
  printf("records %zu, max file_id %u, token_dir %s\n", out.size(), next_file_id, token_dir.c_str());
  for (auto &kv : by_type) printf("  file_type %2d: %6zu (%.1f%%)\n", kv.first, kv.second, 100.0 * (double)kv.second / (double)out.size());
  printf("  with local: %zu (%.1f%%), with generate: %zu, with file_reference: %zu (%.1f%%)\n", loc,
         100.0 * (double)loc / (double)out.size(), gen, ref, 100.0 * (double)ref / (double)out.size());
  return 0;
}

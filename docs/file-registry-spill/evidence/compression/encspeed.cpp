// Encode throughput of the field-level formats (C1 per record, C2 4 KiB blocks incl. block assembly), one core.
#define main bench_main
#include "bench.cpp"
#undef main
int main(int argc, char **argv) {
  auto recs_all = load_recs(argv[1]);
  std::vector<Rec> recs(recs_all.begin() + 100000, recs_all.end());
  Ctx ctx;
  for (auto &r : recs_all) if (r.local_kind && r.local_path.find("/temp/") == std::string::npos) { auto pos = r.local_path.find('/', strlen("/var/lib/telegram-bot-api/")); ctx.files_dir = r.local_path.substr(0, pos + 1); break; }
  ctx.temp_dir = "/var/lib/telegram-bot-api/temp/";
  for (int rep = 0; rep < 3; rep++) {
    auto t0 = Clock::now();
    size_t tot = 0; std::string e;
    for (auto &r : recs) { e.clear(); encode(r, ctx, nullptr, e); tot += e.size(); }
    auto t1 = Clock::now();
    Store st = make_c2_blocks(recs, ctx, 4096);
    auto t2 = Clock::now();
    printf("C1 encode: %.0f ns/record (%.1f B/rec); C2 4K encode+block assembly: %.0f ns/record (%zu blocks)\n",
           secs(t0, t1) * 1e9 / (double)recs.size(), (double)tot / (double)recs.size(), secs(t1, t2) * 1e9 / (double)recs.size(), st.raw_units.size());
  }
}

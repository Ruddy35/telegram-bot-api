// ---------------- main ----------------
int main(int argc, char **argv) {
  SET_VERBOSITY_LEVEL(VERBOSITY_NAME(ERROR));
  Options o;
  for (int i = 1; i < argc; i++) {
    string a = argv[i];
    auto val = [&](const char *k) -> const char * {
      size_t kl = std::strlen(k);
      return a.compare(0, kl, k) == 0 ? a.c_str() + kl : nullptr;
    };
    if (auto v = val("--n=")) o.n = std::strtoull(v, nullptr, 10);
    else if (auto v = val("--download=")) o.download = std::atof(v);
    else if (auto v = val("--upload=")) o.upload = std::atof(v);
    else if (auto v = val("--url=")) o.url = std::atof(v);
    else if (auto v = val("--cold=")) o.cold = std::atof(v);
    else if (auto v = val("--disk=")) o.disk = v;
    else if (auto v = val("--zlevel=")) o.zlevel = std::atoi(v);
    else if (a == "--noise") o.noise = true;
    else if (a == "--oldest") o.oldest = true;
    else if (a == "--no-blobs") o.blobs = false;
    else if (auto v = val("--store=")) X.store = v;
    else if (auto v = val("--codec=")) X.codec = v;
    else if (auto v = val("--batch=")) X.batch = std::strtoull(v, nullptr, 10);
    else if (auto v = val("--wait=")) X.wait = std::atoi(v);
    else if (a == "--s1a") X.s1a = true;
    else if (a == "--no-stats") X.stats = false;
    else if (a == "--no-trim") X.trim = false;
    else if (a == "--jemalloc") X.jemalloc = true;
    else if (auto v = val("--progressive=")) X.progressive = std::atof(v);
    else if (a == "--shuffle-spill") X.shuffle_spill = true;
    else {
      std::fprintf(stderr, "unknown option %s\n", a.c_str());
      return 2;
    }
  }
  CHECK(g_size_fileidinfo == sizeof(FileIdInfoRep));
  std::printf("config: n=%zu download=%.2f upload=%.2f url=%.2f noise=%d select=%s cold=%.2f\n", o.n, o.download, o.upload, o.url,
              o.noise, o.oldest ? "oldest" : "random", o.cold);
  std::printf("sizeof: FileNode=%zu FileIdInfo=%zu (replica %zu) FullRemoteFileLocation=%zu FullLocalFileLocation=%zu "
              "map<FullRemote> value=%zu map<FullLocal> value=%zu\n",
              sizeof(FileNode), g_size_fileidinfo, sizeof(FileIdInfoRep), sizeof(FullRemoteFileLocation),
              sizeof(FullLocalFileLocation), sizeof(std::pair<const FullRemoteFileLocation, FileId>),
              sizeof(std::pair<const FullLocalFileLocation, FileId>));

  Rng rng(20261128);
  // chats: Zipf-like popularity over 20000 chats; 40% supergroups/channels (29-byte file references)
  vector<Dialog> dialogs(20000);
  for (auto &dg : dialogs) {
    dg.channel = rng.d() < 0.40;
    dg.id = dg.channel ? -(1000000000000LL + rng.range(1000000000LL, 2500000000LL))
                       : (rng.d() < 0.8 ? rng.range(100000000LL, 8000000000LL) : -rng.range(100000000LL, 999999999LL));
  }
  std::discrete_distribution<int> msg_dist(msg_w, msg_w + C_COUNT);
  string token = PSTRING() << rng.range(1000000000LL, 8999999999LL) << ":AA" << rng.alnum(33);
  string files_dir = "/var/lib/telegram-bot-api/" + token + "/";
  int64 perm_file_id = 0;

  // foreign allocations (noise): ring of transient blocks + long-lived per-media objects (e.g. DocumentsManager)
  vector<void *> ring(256, nullptr);
  size_t ring_pos = 0;
  vector<void *> foreign;
  auto noise_step = [&](bool media_object) {
    if (!o.noise) return;
    for (int k = 0; k < 3; k++) {
      size_t sz = static_cast<size_t>(48 << rng.range(0, 6));  // 48 B .. 3 KiB
      std::free(ring[ring_pos]);
      ring[ring_pos] = std::malloc(sz);
      ring_pos = (ring_pos + 1) % ring.size();
    }
    if (media_object) foreign.push_back(std::malloc(static_cast<size_t>(rng.range(120, 320))));
  };

  Registry reg;
  vector<uint8> node_cat;  // by node id
  vector<uint8> node_kind;  // 0 remote only, 1 downloaded, 2 uploaded, 3 sent by URL
  node_cat.reserve(o.n * 2 + 16);
  node_kind.reserve(o.n * 2 + 16);
  // harness vectors, reserved before the baseline snapshot so that they never count as registry
  vector<int32> cold_ids;
  cold_ids.reserve(o.n * 2 + 16);
  vector<FileNode *> pending;
  pending.reserve(o.n * 2 + 16);
  static const char *codec_names[] = {"tl", "var", "c1lit", "c1canon", "c2p", "c2pcanon"};
  constexpr int NCODEC = 6;
  vector<uint16> rec_len[NCODEC];
  for (auto &v : rec_len) v.reserve(o.n * 2 + 16);
  auto set_meta = [&](size_t node_id, int cat, int kind) {
    if (node_cat.size() <= node_id) {
      node_cat.resize(node_id + 1, 255);
      node_kind.resize(node_id + 1, 255);
    }
    node_cat[node_id] = static_cast<uint8>(cat);
    node_kind[node_id] = static_cast<uint8>(kind);
  };

  // ---- progressive mode: spill while the registry grows (keep the newest X.progressive share of slots hot) ----
  {
    static const char *more_dirs[] = {"profile_photos", "secret", "secret_thumbnails", "wallpapers", "passport", "temp"};
    for (auto *d : cat_dir) g_prefixes.push_back(files_dir + d + "/");
    for (auto *d : more_dirs) g_prefixes.push_back(files_dir + d + "/");
    g_prefixes.push_back(files_dir);
    std::sort(g_prefixes.begin(), g_prefixes.end(), [](const string &a, const string &b) { return a.size() > b.size(); });
  }
  Codec pcodec{};
  bool p_tl = false;
  size_t p_const = 0;
  vector<ColdBlock> ptable;
  BlockPacker ppacker;
  ppacker.alloc = true;
  ppacker.table = &ptable;
  string pscratch;
  pscratch.reserve(4096);
  size_t p_spilled = 0, p_rec_chunks = 0, p_next = 0, p_cursor = 1;
  bool p_block = X.store == "block";
  if (X.progressive > 0) {
    CHECK(parse_codec(X.codec, pcodec, p_tl, p_const));
    CHECK(X.store == "malloc" || X.store == "block");
    CHECK(p_block || !pcodec.chain);
  }
  auto p_encode = [&](FileNode &n, int32 id, bool anchor, int32 base, const Prev &p, string &out, Prev &c2) {
    if (p_tl) encode_tl(n, out);
    else if (p_const) out.assign(p_const, '\x5a');
    else if (pcodec.chain) encode_c2p(n, id, anchor, base, p, pcodec, out, c2);
    else encode_c2p(n, id, true, id, Prev(), pcodec, out, c2);
  };
  auto p_spill_upto = [&](size_t limit_slot) {
    for (; p_cursor < limit_slot; p_cursor++) {
      auto &up = reg.file_nodes_[p_cursor];
      FileNode *n = up.get();
      if (n == nullptr || (reinterpret_cast<uintptr_t>(n) & 1) != 0) continue;
      if (spill_rejection(*n) != nullptr) continue;
      uint64 tag;
      int32 nid = static_cast<int32>(p_cursor);
      if (p_block) {
        tag = ppacker.add(nid, [&](int32 id, bool anchor, int32 base, const Prev &p, string &out, Prev &c2) {
          p_encode(*n, id, anchor, base, p, out, c2);
        }, pscratch);
      } else {
        Prev c2;
        p_encode(*n, nid, true, nid, Prev(), pscratch, c2);
        char *q = static_cast<char *>(std::malloc(pscratch.size()));
        CHECK(q != nullptr);
        std::memcpy(q, pscratch.data(), pscratch.size());
        p_rec_chunks += chunk_of(q);
        tag = reinterpret_cast<uint64>(q) | 1;
      }
      up.release();
      delete n;
      up.reset(reinterpret_cast<FileNode *>(tag));
      p_spilled++;
    }
  };
  malloc_trim(0);
  Snap s0 = snap();
  print_snap("start", s0);
  double t_build = now_s();
  size_t live_nodes = 0;
  size_t messages = 0, downloads = 0, uploads = 0;
  int64 msg_counter = 1;
  while (live_nodes < o.n) {
    messages++;
    int mc = msg_dist(rng.g);
    auto &dg = dialogs[static_cast<size_t>(std::min<double>(19999.0, std::pow(rng.d(), 3.0) * 20000))];
    DialogId owner(dg.id);
    int64 msg_id = msg_counter++;
    // file reference of message media: 0x01 + int32 + 20 bytes (25) or 0x02 + 2 x int32 + 20 bytes (29)
    string fref;
    fref.push_back(dg.channel ? '\x02' : '\x01');
    for (int k = 0; k < (dg.channel ? 8 : 4); k++) fref.push_back(static_cast<char>((msg_id >> (8 * (k % 4))) & 255));
    fref += rng.bytes(20);
    int dc_pick = static_cast<int>(rng.d() * 100);
    int dc = dc_pick < 10 ? 1 : dc_pick < 45 ? 2 : dc_pick < 50 ? 3 : dc_pick < 90 ? 4 : 5;
    int64 id = static_cast<int64>((rng.u64() >> 2) | (1ULL << 62));  // 19 decimal digits
    int64 access_hash = static_cast<int64>(rng.u64());
    bool uploaded = rng.d() < o.upload;
    bool by_url = !uploaded && rng.d() < o.url;
    bool download = !uploaded && !by_url && rng.d() < o.download;
    FileId url_file;
    if (by_url) {
      string u = PSTRING() << "https://cdn.example.org/" << rng.alnum(static_cast<size_t>(rng.range(30, 170))) << ".jpg";
      url_file = reg.register_url(std::move(u), cat_type[mc], owner);
      live_nodes++;
    }
    FileId main_file;
    int main_cat = mc;
    FileId upload_local;
    auto make_local_path = [&](int c, const char *ext) {
      return PSTRING() << files_dir << cat_dir[c] << "/file_" << perm_file_id++ << '.' << ext;
    };
    if (uploaded) {  // register_local of the HTTP temp file first (FileManager.cpp:4268)
      string tmp = PSTRING() << "/tmp/tdlib-server-tmp" << rng.alnum(6) << '/'
                             << (mc == C_PHOTO ? string("photo.jpg") : rng.alnum(static_cast<size_t>(rng.range(6, 28))) + ".dat");
      upload_local = reg.register_local_new(FullLocalFileLocation(cat_type[mc], tmp, 1732780800000000000ULL + msg_id),
                                            rng.range(10000, 5000000), FileId());
      set_meta(static_cast<size_t>(reg.info(upload_local)->node_id_), mc, 2);
      if (mc == C_PHOTO) reg.file_hash_to_file_id_.set(rng.bytes(32), upload_local);
      live_nodes++;
    }
    if (mc == C_PHOTO) {
      static const int types3[] = {'m', 'x', 'y'};
      static const int types4[] = {'s', 'm', 'x', 'y'};
      static const int types2[] = {'m', 'x'};
      double r = rng.d();
      const int *t = r < 0.6 ? types4 : r < 0.9 ? types3 : types2;
      int cnt = r < 0.6 ? 4 : r < 0.9 ? 3 : 2;
      for (int k = 0; k < cnt; k++) {
        string name = PSTRING() << id << '_' << t[k] << ".jpg";  // PhotoSize.cpp:130, PhotoSizeSource.cpp:193
        int64 sz = (t[k] == 's' ? 1500 : t[k] == 'm' ? 20000 : t[k] == 'x' ? 70000 : 150000) + rng.range(0, 20000);
        auto fid = reg.register_remote(FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, t[k]), id,
                                                              access_hash, DcId::internal(dc), fref),
                                       owner, sz, std::move(name));
        set_meta(static_cast<size_t>(reg.info(fid)->node_id_), C_PHOTO, 0);
        live_nodes++;
        main_file = fid;  // the largest size
        noise_step(false);
      }
    } else {
      string name;
      int64 sz = static_cast<int64>(std::exp(9.0 + 3.0 * rng.d()) * (mc == C_VIDEO ? 50 : 1));
      auto id_name = [&](const char *ext) { return PSTRING() << static_cast<uint64>(id) << '.' << ext; };
      double r = rng.d();
      switch (mc) {  // DocumentsManager.cpp:512-526: real file name, or "<id>.<ext>"
        case C_DOC:
          name = r < 0.7 ? rng.alnum(static_cast<size_t>(rng.range(4, 40))) + ".pdf" : id_name("pdf");
          break;
        case C_VIDEO:
          name = r < 0.2 ? string("IMG_") + rng.alnum(4) + ".MP4"
                         : r < 0.4 ? string("video_2026-11-28_12-34-") + rng.alnum(2) + ".mp4" : id_name("mp4");
          break;
        case C_AUDIO:
          name = rng.alnum(static_cast<size_t>(rng.range(10, 50))) + ".mp3";
          break;
        case C_VOICE:
          name = id_name("oga");
          break;
        case C_ANIM:
          name = r < 0.5 ? string("giphy.mp4") : id_name("mp4");
          break;
        case C_STICKER:
          name = r < 0.5 ? string("sticker.webp") : r < 0.8 ? string("AnimatedSticker.tgs") : string("sticker.webm");
          break;
        case C_VNOTE:
          name = id_name("mp4");
          break;
      }
      main_file = reg.register_remote(
          FullRemoteFileLocation(cat_type[mc], id, access_hash, DcId::internal(dc), fref), owner, sz, std::move(name));
      set_meta(static_cast<size_t>(reg.info(main_file)->node_id_), mc, 0);
      live_nodes++;
      noise_step(true);
      if (rng.d() < thumb_p[mc]) {  // document thumbnail: PhotoSize with the document's id and file reference
        string tname = PSTRING() << id << '_' << static_cast<int>('m') << (mc == C_STICKER ? ".webp" : ".jpg");
        auto tid = reg.register_remote(FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Thumbnail, 'm'), id,
                                                              access_hash, DcId::internal(dc), fref),
                                       owner, 5000 + rng.range(0, 10000), std::move(tname));
        set_meta(static_cast<size_t>(reg.info(tid)->node_id_), C_THUMB, 0);
        live_nodes++;
      }
    }
    if (by_url) {
      reg.merge_url_into_remote(url_file, main_file);
      set_meta(static_cast<size_t>(reg.info(main_file)->node_id_), main_cat, 3);
      live_nodes--;
    }
    if (uploaded) {  // merge(uploaded local, received remote): remote node survives (FileManager.cpp:2193)
      reg.merge_keep_y(upload_local, main_file);
      set_meta(static_cast<size_t>(reg.info(main_file)->node_id_), main_cat, 2);
      live_nodes--;
      uploads++;
    }
    if (download) {  // getFile: downloadFile -> on_download_ok -> register_local(merge) (FileManager.cpp:4885)
      static const char *ext[C_COUNT] = {"jpg", "jpg", "pdf", "mp4", "mp3", "oga", "mp4", "webp", "mp4"};
      auto *mn = reg.node(main_file);
      reg.register_local_new(FullLocalFileLocation(cat_type[main_cat], make_local_path(main_cat, ext[main_cat]),
                                                   1732780800000000000ULL + msg_id),
                             F(*mn, N_size), main_file);
      set_meta(static_cast<size_t>(reg.info(main_file)->node_id_), main_cat, 1);
      downloads++;
    }
    if (X.progressive > 0 && live_nodes >= p_next) {
      size_t sl = reg.file_nodes_.size();
      size_t keep = static_cast<size_t>(X.progressive * static_cast<double>(sl));
      if (sl > keep) p_spill_upto(sl - keep);
      p_next += o.n / 200;
    }
  }
  if (X.progressive > 0) {
    size_t sl = reg.file_nodes_.size();
    size_t keep = static_cast<size_t>(X.progressive * static_cast<double>(sl));
    p_spill_upto(sl - keep);
  }
  t_build = now_s() - t_build;
  Snap s1 = snap();
  print_snap("built", s1);
  size_t slots = reg.file_nodes_.size(), ids = reg.file_id_info_.size();
  std::printf("built %zu live FileNodes from %zu messages in %.2fs: %zu FileIdInfo, %zu node slots (%zu null), "
              "%zu empty_file_ids, remote map %zu, local map %zu, hash map %zu; downloads %zu uploads %zu\n",
              live_nodes, messages, t_build, ids, slots, slots - live_nodes, reg.empty_file_ids_.size(),
              reg.remote_location_to_file_id_.size(), reg.local_location_to_file_id_.size(),
              reg.file_hash_to_file_id_.calc_size(), downloads, uploads);

  // ---- per-component accounting ----
  NodeCost cat_cost[C_COUNT][4];
  size_t cat_cnt[C_COUNT][4] = {};
  NodeCost all;
  for (size_t i = 1; i < slots; i++) {
    auto *n = hot_node(reg.file_nodes_[i]);
    if (!n) continue;
    auto c = node_cost(*n);
    int ct = node_cat[i], kd = node_kind[i];
    auto &cc = cat_cost[ct][kd];
    cc.node += c.node, cc.fref += c.fref, cc.rname += c.rname, cc.url += c.url, cc.path += c.path, cc.ids += c.ids,
        cc.other += c.other, cc.gen += c.gen;
    cat_cnt[ct][kd]++;
    all.node += c.node, all.fref += c.fref, all.rname += c.rname, all.url += c.url, all.path += c.path,
        all.ids += c.ids, all.other += c.other, all.gen += c.gen;
  }
  size_t infos_bytes = 0;
  for (size_t i = 1; i < ids; i++) infos_bytes += chunk_of(reg.file_id_info_[i].get());
  size_t rmap_nodes = 0, rmap_keys = 0, lmap_nodes = 0, lmap_keys = 0;
  for (auto &kv : reg.remote_location_to_file_id_) {
    rmap_nodes += chunk_of(reinterpret_cast<const char *>(&kv) - 32);
    auto fr = kv.first.get_file_reference();
    if (fr.size() > 15) rmap_keys += chunk_of(fr.data());
  }
  for (auto &kv : reg.local_location_to_file_id_) {
    lmap_nodes += chunk_of(reinterpret_cast<const char *>(&kv) - 32);
    lmap_keys += str_heap(kv.first.path_);
  }
  size_t gmap_nodes = 0, gmap_keys = 0;
  for (auto &kv : reg.generate_location_to_file_id_) {
    gmap_nodes += chunk_of(reinterpret_cast<const char *>(&kv) - 32);
    gmap_keys += str_heap(kv.first.original_path_) + str_heap(kv.first.conversion_);
  }
  size_t wfv = wfv_bytes(reg.file_nodes_, W_nodes{}) + wfv_bytes(reg.file_id_info_, W_infos{}) +
               wfv_bytes(reg.empty_file_ids_, W_ints{});
  double N = static_cast<double>(live_nodes);
  std::printf("\n== Component breakdown (glibc chunk bytes = malloc_usable_size + 8), per live FileNode ==\n");
  auto row = [&](const char *name, size_t b) {
    std::printf("  %-52s %9.1f MiB  %7.1f B/node\n", name, MiB(static_cast<double>(b)), static_cast<double>(b) / N);
  };
  row("FileNode objects (464 B -> 480 B chunk)", all.node);
  row("  file_reference_ strings in nodes", all.fref);
  row("  remote_name_ strings in nodes", all.rname);
  row("  url_ strings in nodes", all.url);
  row("  local path strings in nodes", all.path);
  row("  file_ids_ vector buffers", all.ids);
  row("  other (partial locations, key strings)", all.other);
  row("  generate_ locations (URL sends) with strings", all.gen);
  size_t nodes_total = all.total();
  row("= FileNode with owned heap", nodes_total);
  row("FileIdInfo objects (24 B -> 32 B chunk)", infos_bytes);
  row("WaitFreeVector storage (file_nodes_, file_id_info_, empty_file_ids_)", wfv);
  row("remote_location_to_file_id_ nodes (152 B -> 160 B)", rmap_nodes);
  row("  file_reference_ copies in remote keys", rmap_keys);
  row("local_location_to_file_id_ nodes (88 B -> 96 B)", lmap_nodes);
  row("  path copies in local keys", lmap_keys);
  row("generate_location_to_file_id_ nodes (112 B -> 128 B)", gmap_nodes);
  row("  URL copies in generate keys", gmap_keys);
  size_t registry_total = nodes_total + infos_bytes + wfv + rmap_nodes + rmap_keys + lmap_nodes + lmap_keys + gmap_nodes + gmap_keys;
  row("= registry (excluding file_hash_to_file_id_)", registry_total);
  std::printf("  measured used-heap delta for the build (includes hash map, noise if any): %.1f MiB (%.1f B/node)\n",
              MiB(static_cast<double>(s1.used - s0.used)), static_cast<double>(s1.used - s0.used) / N);
  std::printf("  measured live operator-new allocations: %.2f per node; chunk bytes %.1f MiB\n",
              static_cast<double>(s1.allocs - s0.allocs) / N, MiB(static_cast<double>(s1.chunk - s0.chunk)));
  std::printf("  per file_node slot (metric file_node = file_nodes_.size() = %zu, td-patch 0001): node+heap %.1f B, "
              "registry %.1f B; per file_id (%zu): registry %.1f B\n",
              slots, static_cast<double>(nodes_total) / static_cast<double>(slots),
              static_cast<double>(registry_total) / static_cast<double>(slots), ids,
              static_cast<double>(registry_total) / static_cast<double>(ids));
  // allocation-site view: what a heap profile would attribute to FileManager code (register_*/merge) versus
  // strings created by callers (DocumentsManager/PhotoSize create file_reference and remote_name, then move them in)
  size_t fm_sites = all.node + all.ids + all.path + infos_bytes + wfv + rmap_nodes + rmap_keys + lmap_nodes + lmap_keys + gmap_nodes + gmap_keys;
  std::printf("  allocated inside FileManager code: %.1f B/node; allocated by callers and moved into nodes "
              "(file_reference_, remote_name_): %.1f B/node\n",
              static_cast<double>(fm_sites) / N, static_cast<double>(all.fref + all.rname) / N);

  std::printf("\n== Per category: nodes, bytes per node (node+owned heap) ==\n");
  static const char *kind_name[4] = {"remote", "downloaded", "uploaded", "by_url"};
  for (int ct = 0; ct < C_COUNT; ct++) {
    for (int kd = 0; kd < 4; kd++) {
      if (!cat_cnt[ct][kd]) continue;
      auto &cc = cat_cost[ct][kd];
      double k = static_cast<double>(cat_cnt[ct][kd]);
      std::printf("  %-11s %-10s %7zu (%4.1f%%)  node %5.1f fref %4.1f rname %4.1f path %5.1f ids %4.1f url %5.1f gen %5.1f = %6.1f B\n",
                  cat_name[ct], kind_name[kd], cat_cnt[ct][kd], 100.0 * k / N, cc.node / k, cc.fref / k, cc.rname / k,
                  cc.path / k, cc.ids / k, cc.url / k, cc.gen / k, cc.total() / k);
    }
  }

  // ---- rounding: requested vs chunk ----
  {
    size_t req = 0, chk = 0;
    for (size_t i = 1; i < slots; i++) {
      auto *n = hot_node(reg.file_nodes_[i]);
      if (!n) continue;
      req += sizeof(FileNode);
      chk += chunk_of(n);
      auto &s = F(*n, N_rname);
      if (s.capacity() > 15) req += s.capacity() + 1, chk += chunk_of(s.data());
      auto &ids2 = F(*n, N_ids);
      req += ids2.capacity() * sizeof(FileId);
      chk += chunk_of(ids2.data());
      auto &rem = F(*n, N_remote);
      if (rem.full) {
        auto fr = rem.full.value().get_file_reference();
        if (fr.size() > 15) req += fr.size() + 1, chk += chunk_of(fr.data());
      }
    }
    std::printf("\n  malloc rounding for nodes+rname+fref+ids: requested %.1f MiB, chunks %.1f MiB (+%.1f%%)\n",
                MiB(static_cast<double>(req)), MiB(static_cast<double>(chk)), 100.0 * (static_cast<double>(chk) / static_cast<double>(req) - 1));
  }


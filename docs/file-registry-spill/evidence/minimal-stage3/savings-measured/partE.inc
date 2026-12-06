
  // ================= Stage 3 alone =================
  if (X.progressive > 0) {
    size_t store = p_block ? ppacker.blocks * 4096 + chunk_of(ptable.data()) : p_rec_chunks;
    std::printf("\n== PROGRESSIVE Stage 3 during the build: spilled %zu of %zu live nodes (%.1f%%), store=%s codec=%s, "
                "store %.1f MiB = %.1f B/rec ==\n",
                p_spilled, live_nodes, 100.0 * static_cast<double>(p_spilled) / N, X.store.c_str(), X.codec.c_str(),
                MiB(static_cast<double>(store)), static_cast<double>(store) / static_cast<double>(p_spilled));
    std::printf("  REGISTRY (used-heap delta of the build): %.1f MiB = %.1f B per node; RSS %.1f MiB (start %.1f), arena %.1f "
                "MiB, free in arena %.1f MiB\n",
                MiB(static_cast<double>(s1.used - s0.used)), static_cast<double>(s1.used - s0.used) / N, MiB(static_cast<double>(s1.rss)),
                MiB(static_cast<double>(s0.rss)), MiB(static_cast<double>(s1.arena)), MiB(static_cast<double>(s1.fre)));
    double tt = now_s();
    malloc_trim(0);
    tt = now_s() - tt;
    Snap t1 = snap();
    print_snap("after malloc_trim(0)", t1);
    std::printf("  malloc_trim(0) took %.1f ms, returned %.1f MiB\n", tt * 1e3, MiB(static_cast<double>(s1.rss) - static_cast<double>(t1.rss)));
    std::fflush(stdout);
    std::_Exit(0);
  }
  std::printf("\n== Residual per FILE kept resident by Stage 3 alone (measured component chunks / live nodes) ==\n");
  std::printf("  slot (8 B x %zu slots incl. %zu null)          %6.1f B\n", slots, slots - live_nodes,
              8.0 * static_cast<double>(slots) / N);
  std::printf("  FileIdInfo chunk 32 B x %zu ids                 %6.1f B\n", ids, static_cast<double>(infos_bytes) / N);
  std::printf("  WaitFreeVector storage (both vectors)           %6.1f B\n", static_cast<double>(wfv) / N);
  std::printf("  remote map node 160 B                           %6.1f B\n", static_cast<double>(rmap_nodes) / N);
  std::printf("  remote map key file_reference_ copy             %6.1f B\n", static_cast<double>(rmap_keys) / N);
  std::printf("  local map node + path copy                      %6.1f B\n",
              static_cast<double>(lmap_nodes + lmap_keys) / N);
  std::printf("  = residual without the record                   %6.1f B (index/table part of the registry %.1f MiB)\n",
              static_cast<double>(infos_bytes + wfv + rmap_nodes + rmap_keys + lmap_nodes + lmap_keys + gmap_nodes + gmap_keys) / N,
              MiB(static_cast<double>(infos_bytes + wfv + rmap_nodes + rmap_keys + lmap_nodes + lmap_keys + gmap_nodes + gmap_keys)));

  // ---- optional Stage 1a: FileIdInfo inline (8 B) in pointer-stable chunks 64, 128, ..., 32768, then 32768 ----
  vector<void *> s1a_chunks;
  s1a_chunks.reserve(64);
  if (X.s1a) {
    Snap a0 = snap();
    size_t cap = 0, csz = 64;
    while (cap < ids) {
      auto *p = static_cast<uint64 *>(std::malloc(csz * 8));
      CHECK(p != nullptr);
      size_t lim = std::min(csz, ids - cap);
      for (size_t k = 0; k < lim; k++) {
        auto *fi = reg.file_id_info_[cap + k].get();
        p[k] = fi ? (static_cast<uint64>(static_cast<uint32>(fi->node_id_)) | (fi->pin_flag_ ? (uint64(1) << 32) : 0)) : 0;
      }
      s1a_chunks.push_back(p);
      cap += csz;
      if (csz < 32768) csz *= 2;
    }
    reg.file_id_info_ = InfosVec();  // frees the 24 B FileIdInfo objects and the pointer storage
    Snap a1 = snap();
    print_delta("Stage 1a emulation (inline 8 B FileIdInfo)", a0, a1, live_nodes);
  }

  // ---- eligibility and the cold set ----
  vector<int32> live_ids;
  size_t inel = 0;
  std::map<string, size_t> inel_by;
  for (size_t i = 1; i < slots; i++) {
    auto *n = hot_node(reg.file_nodes_[i]);
    if (!n) continue;
    if (auto *why = spill_rejection(*n)) {
      inel++;
      inel_by[why]++;
      continue;
    }
    live_ids.push_back(static_cast<int32>(i));
  }
  size_t n_cold = static_cast<size_t>(o.cold * static_cast<double>(live_nodes));
  if (n_cold > live_ids.size()) n_cold = live_ids.size();
  if (!o.oldest) std::shuffle(live_ids.begin(), live_ids.end(), rng.g);
  cold_ids.assign(live_ids.begin(), live_ids.begin() + static_cast<std::ptrdiff_t>(n_cold));
  std::sort(cold_ids.begin(), cold_ids.end());
  if (X.shuffle_spill) std::shuffle(cold_ids.begin(), cold_ids.end(), rng.g);
  vector<int32>().swap(live_ids);
  std::printf("\n== Cold set: %.0f%% of %zu live nodes (%s), ineligible %zu (%.2f%%)", o.cold * 100, live_nodes,
              o.oldest ? "oldest first" : "random", inel, 100.0 * static_cast<double>(inel) / N);
  for (auto &kv : inel_by) std::printf(" %s=%zu", kv.first.c_str(), kv.second);
  std::printf("; cold %zu ==\n", cold_ids.size());

  // ---- record-size distributions of every codec over the cold set, in spill order (ascending node id) ----
  string scratch;
  scratch.reserve(4096);
  if (X.stats) {
    double t0 = now_s();
    Codec cs[NCODEC];
    bool tlx;
    size_t cn;
    for (int k = 1; k < NCODEC; k++) parse_codec(codec_names[k], cs[k], tlx, cn);
    BlockPacker pk[NCODEC];
    for (auto nid : cold_ids) {
      FileNode &n = *reg.file_nodes_[nid];
      encode_tl(n, scratch);
      rec_len[0].push_back(static_cast<uint16>(scratch.size()));
      pk[0].add(nid, [&](int32, bool, int32, const Prev &, string &out, Prev &) { encode_tl(n, out); }, scratch);
      for (int k = 1; k < NCODEC; k++) {
        if (!cs[k].chain) {
          Prev ctx;
          encode_c2p(n, nid, true, nid, Prev(), cs[k], scratch, ctx);
          rec_len[k].push_back(static_cast<uint16>(scratch.size()));
          pk[k].add(nid, [&](int32 id, bool, int32, const Prev &, string &out, Prev &c2) {
            encode_c2p(n, id, true, id, Prev(), cs[k], out, c2);
          }, scratch);
        } else {
          pk[k].add(nid, [&](int32 id, bool anchor, int32 base, const Prev &p, string &out, Prev &c2) {
            encode_c2p(n, id, anchor, base, p, cs[k], out, c2);
          }, scratch);
          rec_len[k].push_back(static_cast<uint16>(scratch.size()));
        }
      }
    }
    for (auto &p : pk)
      if (p.open) p.close_block();
    double dt = now_s() - t0;
    std::printf("  encoded %zu nodes x %d codecs in %.2fs\n", cold_ids.size(), NCODEC, dt);
    std::printf("  %-9s %7s %5s %5s %5s %5s | %-26s | %-46s\n", "codec", "mean", "p50", "p90", "p99", "max",
                "one malloc per record", "4080-B blocks (4096-B chunk + 32-B table entry)");
    for (int k = 0; k < NCODEC; k++) {
      auto v = rec_len[k];
      std::sort(v.begin(), v.end());
      double sum = 0, chunk = 0;
      for (auto x : rec_len[k]) sum += x, chunk += static_cast<double>(glibc_chunk(x));
      double cnt = static_cast<double>(v.size());
      auto pct = [&](double q) { return v[std::min(v.size() - 1, static_cast<size_t>(q * cnt))]; };
      auto &p = pk[k];
      double eff = (static_cast<double>(p.blocks) * (4096.0 + 32.0)) / static_cast<double>(p.records);
      std::printf("  %-9s %7.1f %5u %5u %5u %5u | chunk %6.1f B = %6.1f MiB | %6zu blocks, %5.1f rec/blk, %6.1f B/rec = %5.1f MiB, waste %4.1f%%\n",
                  codec_names[k], sum / cnt, pct(0.5), pct(0.9), pct(0.99), v.back(), chunk / cnt, MiB(chunk), p.blocks,
                  static_cast<double>(p.records) / static_cast<double>(p.blocks), eff, MiB(eff * cnt),
                  100.0 * static_cast<double>(p.tail_waste) / (static_cast<double>(p.blocks) * BLOCK_BYTES));
    }
    // per category (node kind) means for tl / c1lit / c2p
    std::printf("  per category, mean record bytes [tl | var | c1lit | c1canon | c2p | c2pcanon] (count):\n");
    static const char *kind_name[4] = {"remote", "downloaded", "uploaded", "by_url"};
    for (int ct = 0; ct < C_COUNT; ct++) {
      for (int kd = 0; kd < 4; kd++) {
        double s[NCODEC] = {};
        size_t c = 0;
        for (size_t i = 0; i < cold_ids.size(); i++) {
          if (node_cat[cold_ids[i]] != ct || node_kind[cold_ids[i]] != kd) continue;
          c++;
          for (int k = 0; k < NCODEC; k++) s[k] += rec_len[k][i];
        }
        if (!c) continue;
        double cc = static_cast<double>(c);
        std::printf("    %-11s %-10s %7zu: %6.1f %6.1f %6.1f %6.1f %6.1f %6.1f\n", cat_name[ct], kind_name[kd], c, s[0] / cc,
                    s[1] / cc, s[2] / cc, s[3] / cc, s[4] / cc, s[5] / cc);
      }
    }
  }

  if (X.store == "none") {
    std::fflush(stdout);
    std::_Exit(0);
  }

  // ---- the emulation: records replace the cold nodes, slots keep a tagged value ----
  Codec codec{};
  bool is_tl = false;
  size_t const_n = 0;
  CHECK(parse_codec(X.codec, codec, is_tl, const_n));
  CHECK(X.store == "malloc" || X.store == "block");
  bool block = X.store == "block";
  CHECK(block || !codec.chain);  // chains need a block context
  vector<ColdBlock> table;
  BlockPacker packer;
  packer.alloc = true;
  packer.table = &table;
  string cbuf;
  auto encode_one = [&](FileNode &n, int32 id, bool anchor, int32 base, const Prev &p, string &out, Prev &c2) {
    if (is_tl) {
      encode_tl(n, out);
    } else if (const_n) {
      out.assign(const_n, '\x5a');
      std::memcpy(&out[0], &id, std::min<size_t>(4, const_n));
    } else if (codec.chain) {
      encode_c2p(n, id, anchor, base, p, codec, out, c2);
    } else {
      encode_c2p(n, id, true, id, Prev(), codec, out, c2);
    }
  };
  {
    FILE *f = std::fopen("/proc/self/clear_refs", "w");  // resets VmHWM to the current RSS
    if (f) std::fputs("5", f), std::fclose(f);
  }
  Snap e0 = snap();
  print_snap("before Stage 3", e0);
  size_t rec_chunks = 0, rec_bytes = 0;
  size_t base_acc = g_chunk;
  size_t peak_acc = 0;
  double te = now_s();
  size_t batch = X.batch == 0 ? cold_ids.size() : X.batch;
  auto flush = [&]() {
    for (auto *p : pending) delete p;
    pending.clear();
  };
  for (auto nid : cold_ids) {
    FileNode &n = *reg.file_nodes_[nid];
    uint64 tag;
    if (block) {
      tag = packer.add(nid, [&](int32 id, bool anchor, int32 base, const Prev &p, string &out, Prev &c2) {
        encode_one(n, id, anchor, base, p, out, c2);
      }, scratch);
      rec_bytes += scratch.size();
    } else {
      Prev c2;
      encode_one(n, nid, true, nid, Prev(), scratch, c2);
      char *p = static_cast<char *>(std::malloc(scratch.size()));
      CHECK(p != nullptr);
      std::memcpy(p, scratch.data(), scratch.size());
      rec_chunks += chunk_of(p);
      rec_bytes += scratch.size();
      tag = reinterpret_cast<uint64>(p) | 1;
    }
    pending.push_back(reg.file_nodes_[nid].release());
    reg.file_nodes_[nid].reset(reinterpret_cast<FileNode *>(tag));
    size_t acc = g_chunk + rec_chunks + packer.blocks * 4096;
    if (acc > peak_acc) peak_acc = acc;
    if (pending.size() >= batch) flush();
  }
  flush();
  if (packer.open) packer.close_block();
  te = now_s() - te;
  Snap e1 = snap();
  print_snap("after Stage 3 (no trim)", e1);
  double cold = static_cast<double>(cold_ids.size());
  size_t store_bytes = block ? packer.blocks * 4096 + chunk_of(table.data()) : rec_chunks;
  std::printf("  store=%s codec=%s batch=%zu: %zu records, payload %.1f B/rec, store %.1f MiB = %.1f B/rec%s; %.2f us/node\n",
              X.store.c_str(), X.codec.c_str(), batch, cold_ids.size(), static_cast<double>(rec_bytes) / cold,
              MiB(static_cast<double>(store_bytes)), static_cast<double>(store_bytes) / cold,
              block ? (PSTRING() << " (" << packer.blocks << " blocks, " << packer.rollovers << " rollovers, table "
                                 << chunk_of(table.data()) << " B)").c_str()
                    : "",
              1e6 * te / cold);
  print_delta("Stage 3 (free cold nodes, add records)", e0, e1, cold_ids.size());
  std::printf("  transient peak of live chunks during the emulation: +%.1f MiB over the start (%s), VmHWM %.1f MiB "
              "(RSS at start %.1f)\n",
              MiB(static_cast<double>(peak_acc) - static_cast<double>(base_acc)), batch == 1 ? "per-node free" : "batched",
              MiB(static_cast<double>(read_status_kb("VmHWM:"))), MiB(static_cast<double>(e0.rss)));
  size_t reg_after = X.jemalloc ? 0 : e1.used - s0.used;
  if (!X.jemalloc) {
    std::printf("  REGISTRY after Stage 3: %.1f MiB (before %.1f MiB): saving %.1f MiB = %.1f%%; per original node %.1f B\n",
                MiB(static_cast<double>(reg_after)), MiB(static_cast<double>(s1.used - s0.used)),
                MiB(static_cast<double>(s1.used - s0.used) - static_cast<double>(reg_after)),
                100.0 * (1.0 - static_cast<double>(reg_after) / static_cast<double>(s1.used - s0.used)),
                static_cast<double>(reg_after) / N);
  } else {
    std::printf("  operator-new chunks %.1f MiB + record store %.1f MiB (jemalloc: mallinfo2 is not available)\n",
                MiB(static_cast<double>(g_chunk)), MiB(static_cast<double>(store_bytes)));
  }
  if (X.wait > 0) {  // light allocation activity, lets jemalloc decay purge
    vector<void *> tmp(64, nullptr);
    for (int sec = 1; sec <= X.wait; sec++) {
      double end = now_s() + 1.0;
      size_t it = 0;
      while (now_s() < end) {
        for (auto &p : tmp) std::free(p), p = std::malloc(64 + (it % 7) * 64);
        it++;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      if (sec == 1 || sec % 5 == 0) std::printf("  t=%2ds RSS=%.1f MiB\n", sec, MiB(static_cast<double>(read_status_kb("VmRSS:"))));
    }
    for (auto p : tmp) std::free(p);
  }
  if (X.trim) {
    double tt = now_s();
    malloc_trim(0);
    tt = now_s() - tt;
    Snap e2 = snap();
    print_snap("after malloc_trim(0)", e2);
    std::printf("  malloc_trim(0) took %.1f ms; RSS returned by trim %.1f MiB; RSS vs. before Stage 3 %+.1f MiB\n", tt * 1e3,
                MiB(static_cast<double>(e1.rss) - static_cast<double>(e2.rss)),
                MiB(static_cast<double>(e2.rss) - static_cast<double>(e0.rss)));
  }
  // growth after the spill: 5% new nodes (as fm_mem's reuse test) and, for blocks, their records
  {
    Snap r0 = snap();
    vector<unique_ptr<FileNode>> fresh;
    size_t m = o.n / 20;
    fresh.reserve(m);
    for (size_t i = 0; i < m; i++) {
      string fref = string("\x01", 1) + rng.bytes(24);
      fresh.push_back(td::make_unique<FileNode>(
          LocalFileLocation(),
          NewRemoteFileLocation(RemoteFileLocation(FullRemoteFileLocation(
                                    FileType::Document, static_cast<int64>(rng.u64() >> 1), 1, DcId::internal(2), fref)),
                                FileLocationSource::FromServer),
          nullptr, 1000, 0, PSTRING() << rng.u64() << ".pdf", string(), DialogId(), FileEncryptionKey(), FileId(1, 0),
          static_cast<int8>(1)));
    }
    Snap r1 = snap();
    std::printf("  growth test: %zu new hot nodes after Stage 3: used %+.1f MiB, RSS %+.1f MiB, arena %+.1f MiB\n", m,
                MiB(static_cast<double>(r1.used) - static_cast<double>(r0.used)),
                MiB(static_cast<double>(r1.rss) - static_cast<double>(r0.rss)),
                MiB(static_cast<double>(r1.arena) - static_cast<double>(r0.arena)));
    // spill them too (same store), then free them: does the store reuse the holes?
    Snap r2 = snap();
    size_t idx = 0;
    for (auto &fn : fresh) {
      int32 fake_id = static_cast<int32>(slots + idx++);
      if (block) {
        packer.add(fake_id, [&](int32 id, bool anchor, int32 base, const Prev &p, string &out, Prev &c2) {
          encode_one(*fn, id, anchor, base, p, out, c2);
        }, scratch);
      } else {
        Prev c2;
        encode_one(*fn, fake_id, true, fake_id, Prev(), scratch, c2);
        char *p = static_cast<char *>(std::malloc(scratch.size()));
        std::memcpy(p, scratch.data(), scratch.size());
        (void)p;  // leaked on purpose (the store would own it)
      }
      fn.reset();
    }
    Snap r3 = snap();
    std::printf("  ...and spilled: used %+.1f MiB, RSS %+.1f MiB, arena %+.1f MiB (records of new nodes %s)\n",
                MiB(static_cast<double>(r3.used) - static_cast<double>(r2.used)),
                MiB(static_cast<double>(r3.rss) - static_cast<double>(r2.rss)),
                MiB(static_cast<double>(r3.arena) - static_cast<double>(r2.arena)), block ? "in new blocks" : "malloc'ed");
  }
  std::fflush(stdout);
  std::_Exit(0);
}

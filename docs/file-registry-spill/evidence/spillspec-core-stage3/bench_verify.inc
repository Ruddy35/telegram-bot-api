// appended to main() via -DBENCH: cost of a TL-style exact oracle (prototype store_node) for two nodes plus memcmp,
// and of a full restore with the prototype record (parse + FileNode construction)
static void bench(const FileNode &n) {
  const int N = 1000000;
  td::TlStorerCalcLength calc;
  td::spill_proto::store_node(n, calc);
  size_t len = calc.get_length();
  string a(len, '\0'), b(len, '\0');
  auto t0 = std::chrono::steady_clock::now();
  size_t eq = 0;
  for (int i = 0; i < N; i++) {
    td::TlStorerUnsafe s1(td::MutableSlice(a).ubegin());
    td::spill_proto::store_node(n, s1);
    td::TlStorerUnsafe s2(td::MutableSlice(b).ubegin());
    td::spill_proto::store_node(n, s2);
    eq += std::memcmp(a.data(), b.data(), len) == 0;
    asm volatile("" ::: "memory");
  }
  auto t1 = std::chrono::steady_clock::now();
  size_t ok = 0;
  for (int i = 0; i < N; i++) {
    auto p = proto_roundtrip(n);
    ok += p != nullptr;
  }
  auto t2 = std::chrono::steady_clock::now();
  std::printf("record %zu B; oracle x2 + memcmp: %.0f ns/node (eq %zu); prototype TL store+parse+construct: %.0f ns/node\n", len,
              std::chrono::duration<double, std::nano>(t1 - t0).count() / N, eq,
              std::chrono::duration<double, std::nano>(t2 - t1).count() / N);
}

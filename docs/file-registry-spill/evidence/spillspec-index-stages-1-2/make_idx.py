# Produces FileManager_idx.cpp from the original FileManager.cpp: the Stage-2 call-site rewrite (FpIndex is
# authoritative; no reference into the index survives any call), with the old std::map kept only as a checker.
# The class layout is unchanged (indexes live in a side table keyed by FileManager*), so the object file links
# against the unchanged libtdcore. Every replacement must apply exactly once.
import sys
src, dst = sys.argv[1], sys.argv[2]
text = open(src).read()

def rep(old, new):
    global text
    n = text.count(old)
    assert n == 1, (n, old[:100])
    text = text.replace(old, new)

rep('#include "td/telegram/files/FileManager.h"\n',
    '#include <map>\n#include <memory>\n#include <cstdio>\n#include "fp_keys.h"\n#include "td/utils/Random.h"\n'
    '#include "td/telegram/files/FileManager.h"\n')

rep('int VERBOSITY_NAME(update_file) = VERBOSITY_NAME(INFO);\n', '''int VERBOSITY_NAME(update_file) = VERBOSITY_NAME(INFO);

namespace {
struct IdxState {
  spec::FpIndex remote, local, generate;
  spec::FpKey key{Random::secure_uint64(), Random::secure_uint64()};
  int64 checks = 0, mismatches = 0;
  std::map<std::string, int64> per_site;
};
std::map<const void *, std::unique_ptr<IdxState>> idx_states;
IdxState &idx(const void *fm) {
  auto &p = idx_states[fm];
  if (p == nullptr) {
    p = std::make_unique<IdxState>();
  }
  return *p;
}
void idx_check(IdxState &s, FileId from_map, int32 from_index, const char *where) {
  s.checks++;
  s.per_site[where]++;
  if (from_map.get() != from_index) {
    if (s.mismatches++ < 5) {
      LOG(ERROR) << "INDEX MISMATCH in " << where << ": std::map " << from_map << ", FpIndex " << from_index;
    }
  }
}
}  // namespace
''')

# destructor: report and drop the side table entry
rep('''FileManager::~FileManager() {
''', '''FileManager::~FileManager() {
  {
    auto it = idx_states.find(this);
    if (it != idx_states.end()) {
      auto &s = *it->second;
      for (auto &site : s.per_site) {
        std::printf("IDX: checks in %s: %lld\\n", site.first.c_str(), static_cast<long long>(site.second));
      }
      std::printf("IDX: checks=%lld mismatches=%lld sizes remote %zu/%zu local %zu/%zu "
                  "generate %zu/%zu (FpIndex/std::map); FpIndex bytes %zu\\n",
                  static_cast<long long>(s.checks),
                  static_cast<long long>(s.mismatches), s.remote.size(), remote_location_to_file_id_.size(),
                  s.local.size(), local_location_to_file_id_.size(), s.generate.size(),
                  generate_location_to_file_id_.size(),
                  s.remote.memory_bytes() + s.local.memory_bytes() + s.generate.memory_bytes());
      std::fflush(stdout);
      idx_states.erase(it);
    }
  }
''')

# 1581: on_recheck_full_local_location
rep('''  auto file_id_it = local_location_to_file_id_.find(checked_location);
  if (file_id_it == local_location_to_file_id_.end()) {
    return;
  }
  auto file_id = file_id_it->second;

  on_check_full_local_location(''', '''  auto &st = idx(this);
  auto v = st.local.find(spec::fp_local(checked_location, st.key));
  auto file_id_it = local_location_to_file_id_.find(checked_location);
  idx_check(st, file_id_it == local_location_to_file_id_.end() ? FileId() : file_id_it->second, v, "recheck");
  if (v == 0) {
    return;
  }
  auto file_id = FileId(v, 0);

  on_check_full_local_location(''')

# 1655: register_empty
rep('''  auto location = FullLocalFileLocation(type, "", 0);
  auto &file_id = local_location_to_file_id_[location];
  if (file_id.is_valid()) {
    return file_id;
  }
  file_id = next_file_id();
''', '''  auto location = FullLocalFileLocation(type, "", 0);
  auto &st = idx(this);
  auto fp = spec::fp_local(location, st.key);
  auto &map_file_id = local_location_to_file_id_[location];
  auto v = st.local.find(fp);
  idx_check(st, map_file_id, v, "register_empty");
  if (v != 0) {
    return FileId(v, 0);
  }
  auto file_id = next_file_id();
  st.local.insert(fp, file_id.get());
  map_file_id = file_id;
''')

# 1677: on_file_unlink
rep('''  auto it = local_location_to_file_id_.find(location);
  if (it == local_location_to_file_id_.end()) {
    return;
  }
  auto file_id = it->second;
  auto file_node = get_sync_file_node(file_id);''', '''  auto &st = idx(this);
  auto v = st.local.find(spec::fp_local(location, st.key));
  auto it = local_location_to_file_id_.find(location);
  idx_check(st, it == local_location_to_file_id_.end() ? FileId() : it->second, v, "on_file_unlink");
  if (v == 0) {
    return;
  }
  auto file_id = FileId(v, 0);
  auto file_node = get_sync_file_node(file_id);''')

# 1700: register_local
rep('''  auto &file_id = local_location_to_file_id_[location];
  bool is_new = false;
  if (!file_id.is_valid()) {
    file_id = next_file_id();
    LOG(INFO) << "Register " << location << " as " << file_id;
''', '''  auto &st = idx(this);
  auto local_fp = spec::fp_local(location, st.key);
  auto &map_file_id = local_location_to_file_id_[location];
  FileId file_id(st.local.find(local_fp), 0);
  idx_check(st, map_file_id, file_id.get(), "register_local");
  bool is_new = false;
  if (!file_id.is_valid()) {
    file_id = next_file_id();
    st.local.insert(local_fp, file_id.get());
    map_file_id = file_id;
    LOG(INFO) << "Register " << location << " as " << file_id;
''')
rep('''          node = get_file_node(main_file_id);
        }
        file_id = main_file_id;
      }
      try_flush_node(node, "register_local");''', '''          node = get_file_node(main_file_id);
        }
        file_id = main_file_id;
        st.local.assign(local_fp, main_file_id.get());  // looked up again: no reference survived merge()
        map_file_id = main_file_id;
      }
      try_flush_node(node, "register_local");''')

# 1776: register_remote (bots)
rep('''    auto &other_id = remote_location_to_file_id_[location];
    if (other_id.is_valid() && get_file_node(other_id)->remote_.full_source == FileLocationSource::FromServer) {''',
    '''    auto &st = idx(this);
    auto remote_fp = spec::fp_remote(location, st.key);
    auto &map_other_id = remote_location_to_file_id_[location];
    FileId other_id(st.remote.find(remote_fp), 0);
    idx_check(st, map_other_id, other_id.get(), "register_remote");
    if (other_id.is_valid() && get_file_node(other_id)->remote_.full_source == FileLocationSource::FromServer) {''')
rep('''    file_id = next_file_id();
    if (other_id.empty()) {
      other_id = file_id;
    } else {
      merge_file_id = other_id;
    }''', '''    file_id = next_file_id();
    if (other_id.empty()) {
      st.remote.insert(remote_fp, file_id.get());
      map_other_id = file_id;
    } else {
      merge_file_id = other_id;
    }''')

# 1844: do_register_generate
rep('''  auto &file_id = generate_location_to_file_id_[*generate];
  if (!file_id.is_valid()) {
    file_id = next_file_id();''', '''  auto &st = idx(this);
  auto generate_fp = spec::fp_generate(*generate, st.key);
  auto &map_file_id = generate_location_to_file_id_[*generate];
  FileId file_id(st.generate.find(generate_fp), 0);
  idx_check(st, map_file_id, file_id.get(), "do_register_generate");
  if (!file_id.is_valid()) {
    file_id = next_file_id();
    st.generate.insert(generate_fp, file_id.get());
    map_file_id = file_id;''')

# 1950: register_file lambda (FileDb only; compiled and kept equivalent)
rep('''  auto register_location = [&](const auto &location, auto &mp) -> FileId * {
    auto &other_id = mp[location];
    if (other_id.empty()) {
      other_id = file_id;
      return &other_id;
    } else {
      to_merge.push_back(other_id);
      return nullptr;
    }
  };''', '''  auto &st = idx(this);
  spec::Fp96 remote_fp{}, local_fp{}, generate_fp{};
  auto register_location = [&](const auto &location, auto &mp, spec::FpIndex &index,
                               const spec::Fp96 &fp) -> FileId * {
    auto &other_id = mp[location];
    auto v = index.find(fp);
    idx_check(st, other_id, v, "register_file");
    if (v == 0) {
      index.insert(fp, file_id.get());
      other_id = file_id;
      return &other_id;
    } else {
      to_merge.push_back(FileId(v, 0));
      return nullptr;
    }
  };''')
rep('''      new_remote_file_id = register_location(*full_remote_location, remote_location_to_file_id_);''',
    '''      remote_fp = spec::fp_remote(*full_remote_location, st.key);
      new_remote_file_id = register_location(*full_remote_location, remote_location_to_file_id_, st.remote, remote_fp);''')
rep('''    new_local_file_id = register_location(*full_local_location, local_location_to_file_id_);''',
    '''    local_fp = spec::fp_local(*full_local_location, st.key);
    new_local_file_id = register_location(*full_local_location, local_location_to_file_id_, st.local, local_fp);''')
rep('''    new_generate_file_id = register_location(*generate_location, generate_location_to_file_id_);''',
    '''    generate_fp = spec::fp_generate(*generate_location, st.key);
    new_generate_file_id =
        register_location(*generate_location, generate_location_to_file_id_, st.generate, generate_fp);''')
rep('''    if (new_remote_file_id != nullptr) {
      *new_remote_file_id = main_file_id;
    }
    if (new_local_file_id != nullptr) {
      *new_local_file_id = main_file_id;
    }
    if (new_generate_file_id != nullptr) {
      *new_generate_file_id = main_file_id;
    }''', '''    if (new_remote_file_id != nullptr) {
      *new_remote_file_id = main_file_id;
      st.remote.assign(remote_fp, main_file_id.get());
    }
    if (new_local_file_id != nullptr) {
      *new_local_file_id = main_file_id;
      st.local.assign(local_fp, main_file_id.get());
    }
    if (new_generate_file_id != nullptr) {
      *new_generate_file_id = main_file_id;
      st.generate.assign(generate_fp, main_file_id.get());
    }''')

open(dst, 'w').write(text)
print('ok')

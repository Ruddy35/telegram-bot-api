// ---- Prototype of spilling idle FileNodes (feasibility study, not production code) ----
// State lives outside the class, so FileManager.h and the layout of FileManager/FileNode stay unchanged and the object
// can replace FileManager.cpp.o of libtdcore.a. A real patch would make these members of FileManager.
namespace spill_proto {
struct RecordRef {
  uint64 offset;
  uint32 length;
};

class Store {
 public:
  explicit Store(bool use_file) : use_file_(use_file) {
    if (use_file_) {
      const char *dir = std::getenv("TD_SPILL_DIR");
      string path = PSTRING() << (dir != nullptr ? dir : "/tmp") << "/fm-spill-" << ::getpid() << '-'
                              << reinterpret_cast<uintptr_t>(this);
      fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
      LOG_CHECK(fd_ >= 0) << path;
      ::unlink(path.c_str());  // the records are valid only for the lifetime of the instance
    }
  }
  ~Store() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }
  Result<RecordRef> put(Slice data) {
    RecordRef ref{end_, narrow_cast<uint32>(data.size())};
    if (use_file_) {
      auto r = ::pwrite(fd_, data.data(), data.size(), static_cast<off_t>(end_));
      if (r != static_cast<ssize_t>(data.size())) {
        return Status::PosixError(errno, "pwrite");
      }
    } else {
      arena_.append(data.data(), data.size());
    }
    end_ += data.size();
    return ref;
  }
  Result<string> get(RecordRef ref) const {
    string buf(ref.length, '\0');
    if (use_file_) {
      auto r = ::pread(fd_, &buf[0], ref.length, static_cast<off_t>(ref.offset));
      if (r != static_cast<ssize_t>(ref.length)) {
        return Status::PosixError(errno, "pread");
      }
    } else {
      std::memcpy(&buf[0], arena_.data() + ref.offset, ref.length);
    }
    return std::move(buf);
  }
  void drop_page_cache() {
    if (use_file_) {
      ::fdatasync(fd_);
      ::posix_fadvise(fd_, 0, 0, POSIX_FADV_DONTNEED);
    }
  }
  uint64 size() const {
    return end_;
  }
  size_t capacity() const {
    return use_file_ ? 0 : arena_.capacity();
  }

 private:
  bool use_file_;
  int fd_ = -1;
  uint64 end_ = 0;
  string arena_;
};

struct State {
  unique_ptr<Store> store;
  FlatHashMap<int32, RecordRef> spilled;  // FileNodeId -> record; node identifier 0 is never used
  uint64 spill_count = 0;
  uint64 restore_count = 0;
  uint64 skipped_busy = 0;
  vector<double> restore_us;
};

State &get_state(const void *file_manager) {
  static std::map<const void *, unique_ptr<State>> states;
  auto &state = states[file_manager];
  if (state == nullptr) {
    state = td::make_unique<State>();
    const char *backend = std::getenv("TD_SPILL_BACKEND");
    state->store = td::make_unique<Store>(backend != nullptr && Slice(backend) == "file");
  }
  return *state;
}

// everything, which isn't a transfer in progress; a node is spilled only when it has no active query
template <class StorerT>
void store_node(const FileNode &n, StorerT &storer) {
  using td::store;
  bool has_remote_full = static_cast<bool>(n.remote_.full);
  bool has_remote_partial = n.remote_.partial != nullptr;
  bool has_generate = n.generate_ != nullptr;
  bool has_key = !n.encryption_key_.empty();
  bool is_key_secure = n.encryption_key_.is_secure();
  bool has_more_file_ids = n.file_ids_.size() != 1 || n.file_ids_[0] != n.main_file_id_;
  bool has_upload_pause = n.upload_pause_.is_valid();
  BEGIN_STORE_FLAGS();
  STORE_FLAG(has_remote_full);
  STORE_FLAG(has_remote_partial);
  STORE_FLAG(has_generate);
  STORE_FLAG(has_key);
  STORE_FLAG(is_key_secure);
  STORE_FLAG(has_more_file_ids);
  STORE_FLAG(has_upload_pause);
  STORE_FLAG(n.remote_.is_full_alive);
  STORE_FLAG(n.is_download_offset_dirty_);
  STORE_FLAG(n.is_download_limit_dirty_);
  STORE_FLAG(n.get_by_hash_);
  STORE_FLAG(n.can_search_locally_);
  STORE_FLAG(n.need_reload_photo_);
  STORE_FLAG(n.need_load_from_pmc_);
  STORE_FLAG(n.pmc_changed_flag_);
  STORE_FLAG(n.info_changed_flag_);
  STORE_FLAG(n.upload_prefer_small_);
  STORE_FLAG(n.ignore_download_limit_);
  END_STORE_FLAGS();
  store(n.local_, storer);
  if (has_remote_full) {
    store(n.remote_.full.value(), storer);
    store(static_cast<int32>(n.remote_.full_source), storer);
  }
  if (has_remote_partial) {
    store(*n.remote_.partial, storer);
  }
  if (has_generate) {
    store(*n.generate_, storer);
  }
  store(n.size_, storer);
  store(n.expected_size_, storer);
  store(n.remote_name_, storer);
  store(n.url_, storer);
  store(n.owner_dialog_id_, storer);
  if (has_key) {
    store(n.encryption_key_, storer);
  }
  store(n.pmc_id_.get(), storer);
  store(n.main_file_id_.get(), storer);
  store(n.main_file_id_.get_remote(), storer);
  store(static_cast<int32>(n.main_file_id_priority_), storer);
  if (has_more_file_ids) {
    store(narrow_cast<int32>(n.file_ids_.size()), storer);
    for (auto id : n.file_ids_) {
      store(id.get(), storer);
      store(id.get_remote(), storer);
    }
  }
  if (has_upload_pause) {
    store(n.upload_pause_.get_file_id().get(), storer);
    store(n.upload_pause_.get_file_id().get_remote(), storer);
    store(n.upload_pause_.get_internal_upload_id(), storer);
  }
  store(n.last_successful_force_reupload_time_, storer);
  store(n.download_offset_, storer);
  store(n.private_download_limit_, storer);
  store(n.local_ready_prefix_size_, storer);
}

template <class ParserT>
unique_ptr<FileNode> parse_node(ParserT &parser) {
  using td::parse;
  bool has_remote_full, has_remote_partial, has_generate, has_key, is_key_secure, has_more_file_ids, has_upload_pause,
      is_full_alive, is_download_offset_dirty, is_download_limit_dirty, get_by_hash, can_search_locally,
      need_reload_photo, need_load_from_pmc, pmc_changed_flag, info_changed_flag, upload_prefer_small,
      ignore_download_limit;
  BEGIN_PARSE_FLAGS();
  PARSE_FLAG(has_remote_full);
  PARSE_FLAG(has_remote_partial);
  PARSE_FLAG(has_generate);
  PARSE_FLAG(has_key);
  PARSE_FLAG(is_key_secure);
  PARSE_FLAG(has_more_file_ids);
  PARSE_FLAG(has_upload_pause);
  PARSE_FLAG(is_full_alive);
  PARSE_FLAG(is_download_offset_dirty);
  PARSE_FLAG(is_download_limit_dirty);
  PARSE_FLAG(get_by_hash);
  PARSE_FLAG(can_search_locally);
  PARSE_FLAG(need_reload_photo);
  PARSE_FLAG(need_load_from_pmc);
  PARSE_FLAG(pmc_changed_flag);
  PARSE_FLAG(info_changed_flag);
  PARSE_FLAG(upload_prefer_small);
  PARSE_FLAG(ignore_download_limit);
  END_PARSE_FLAGS();
  LocalFileLocation local;
  parse(local, parser);
  NewRemoteFileLocation remote;
  if (has_remote_full) {
    FullRemoteFileLocation full;
    parse(full, parser);
    int32 source;
    parse(source, parser);
    remote.full = std::move(full);
    remote.full_source = static_cast<FileLocationSource>(source);
  }
  remote.is_full_alive = is_full_alive;
  if (has_remote_partial) {
    remote.partial = td::make_unique<PartialRemoteFileLocation>();
    parse(*remote.partial, parser);
  }
  unique_ptr<FullGenerateFileLocation> generate;
  if (has_generate) {
    generate = td::make_unique<FullGenerateFileLocation>();
    parse(*generate, parser);
  }
  int64 size, expected_size;
  parse(size, parser);
  parse(expected_size, parser);
  string remote_name, url;
  parse(remote_name, parser);
  parse(url, parser);
  DialogId owner_dialog_id;
  parse(owner_dialog_id, parser);
  FileEncryptionKey key;
  if (has_key) {
    key.parse(is_key_secure ? FileEncryptionKey::Type::Secure : FileEncryptionKey::Type::Secret, parser);
  }
  uint64 pmc_id;
  parse(pmc_id, parser);
  int32 main_id, main_remote, priority;
  parse(main_id, parser);
  parse(main_remote, parser);
  parse(priority, parser);
  auto node = td::make_unique<FileNode>(std::move(local), std::move(remote), std::move(generate), size, expected_size,
                                        std::move(remote_name), std::move(url), owner_dialog_id, std::move(key),
                                        FileId(main_id, main_remote), static_cast<int8>(priority));
  node->pmc_id_ = FileDbId(pmc_id);
  if (has_more_file_ids) {
    int32 count;
    parse(count, parser);
    node->file_ids_.clear();
    for (int32 i = 0; i < count && !parser.get_error(); i++) {
      int32 id, remote_id;
      parse(id, parser);
      parse(remote_id, parser);
      node->file_ids_.push_back(FileId(id, remote_id));
    }
  }
  if (has_upload_pause) {
    int32 id, remote_id;
    int64 internal_upload_id;
    parse(id, parser);
    parse(remote_id, parser);
    parse(internal_upload_id, parser);
    node->upload_pause_ = FileUploadId(FileId(id, remote_id), internal_upload_id);
  }
  parse(node->last_successful_force_reupload_time_, parser);
  parse(node->download_offset_, parser);
  parse(node->private_download_limit_, parser);
  parse(node->local_ready_prefix_size_, parser);
  node->is_download_offset_dirty_ = is_download_offset_dirty;
  node->is_download_limit_dirty_ = is_download_limit_dirty;
  node->get_by_hash_ = get_by_hash;
  node->can_search_locally_ = can_search_locally;
  node->need_reload_photo_ = need_reload_photo;
  node->need_load_from_pmc_ = need_load_from_pmc;
  node->pmc_changed_flag_ = pmc_changed_flag;
  node->info_changed_flag_ = info_changed_flag;
  node->upload_prefer_small_ = upload_prefer_small;
  node->ignore_download_limit_ = ignore_download_limit;
  return node;
}

bool is_idle(const FileNode &n) {
  return n.download_id_ == 0 && n.upload_id_ == 0 && n.generate_id_ == 0 && n.download_priority_ == 0 &&
         n.upload_priority_ == 0 && n.generate_priority_ == 0 && n.generate_download_priority_ == 0 &&
         n.generate_upload_priority_ == 0 && !n.is_download_started_ && !n.generate_was_update_ &&
         !n.upload_was_update_file_reference_ && !n.download_was_update_file_reference_;
}
}  // namespace spill_proto

void FileManager_spill_all(FileManager *fm) {
  auto &state = spill_proto::get_state(fm);
  for (size_t node_id = 1; node_id < fm->file_nodes_.size(); node_id++) {
    auto &slot = fm->file_nodes_[node_id];
    if (slot == nullptr) {
      continue;
    }
    const FileNode &node = *slot;
    bool busy = !spill_proto::is_idle(node);
    for (auto file_id : node.file_ids_) {
      busy |= fm->file_download_requests_.count(file_id) != 0 || fm->file_upload_requests_.count(file_id) != 0 ||
              fm->pending_user_file_downloads_.count(file_id) != 0;
    }
    if (busy) {
      state.skipped_busy++;
      continue;
    }
    TlStorerCalcLength calc;
    spill_proto::store_node(node, calc);
    string buf(calc.get_length(), '\0');
    TlStorerUnsafe storer(MutableSlice(buf).ubegin());
    spill_proto::store_node(node, storer);
    auto r_ref = state.store->put(buf);
    if (r_ref.is_error()) {
      LOG(ERROR) << "Failed to spill file node: " << r_ref.error();
      return;  // the memory is freed only after the record is written
    }
    state.spilled[static_cast<int32>(node_id)] = r_ref.ok();
    slot.reset();
    state.spill_count++;
  }
  if (std::getenv("TD_SPILL_DROP_CACHE") != nullptr) {
    state.store->drop_page_cache();
  }
}

static FileNode *FileManager_restore(FileManager *fm, int32 node_id) {
  auto &state = spill_proto::get_state(fm);
  auto it = state.spilled.find(node_id);
  if (it == state.spilled.end()) {
    return nullptr;
  }
  auto start = Time::now();
  auto r_data = state.store->get(it->second);
  LOG_CHECK(r_data.is_ok()) << "Can't read a spilled file node: " << r_data.error();  // there is no way back
  log_event::WithVersion<TlParser> parser(r_data.ok());
  parser.set_version(static_cast<int32>(Version::Next) - 1);
  auto node = spill_proto::parse_node(parser);
  parser.fetch_end();
  LOG_CHECK(parser.get_error() == nullptr) << parser.get_error();
  state.spilled.erase(it);
  auto &slot = fm->file_nodes_[node_id];
  slot = std::move(node);
  state.restore_count++;
  state.restore_us.push_back((Time::now() - start) * 1e6);
  return slot.get();
}

static td_api::object_ptr<td_api::file> FileManager_spill_stats(FileManager *fm) {
  auto &state = spill_proto::get_state(fm);
  auto lat = state.restore_us;
  std::sort(lat.begin(), lat.end());
  auto pct = [&](double p) {
    return lat.empty() ? 0 : static_cast<int64>(lat[static_cast<size_t>(p * static_cast<double>(lat.size() - 1))] * 1000);
  };
  double sum = 0;
  for (auto x : lat) {
    sum += x;
  }
  // a file object is (ab)used as a container for the numbers
  return td_api::make_object<td_api::file>(
      -778, static_cast<int64>(state.spilled.size()), static_cast<int64>(state.store->size()),
      td_api::make_object<td_api::localFile>(PSTRING() << "spill_count=" << state.spill_count
                                                       << " restore_count=" << state.restore_count
                                                       << " skipped_busy=" << state.skipped_busy
                                                       << " arena_capacity=" << state.store->capacity()
                                                       << " locator_map_bytes="
                                                       << static_cast<uint64>(state.spilled.bucket_count()) *
                                                              sizeof(std::pair<int32, spill_proto::RecordRef>),
                                             false, false, false, false, pct(0.5), pct(0.99), pct(1.0)),
      td_api::make_object<td_api::remoteFile>(
          PSTRING() << "slow_restores(>20us)=" << std::count_if(lat.begin(), lat.end(), [](double x) { return x > 20; })
                    << " restore_mean_ns=" << (lat.empty() ? 0 : static_cast<int64>(sum / static_cast<double>(lat.size()) * 1000)),
          string(), false, false, static_cast<int64>(lat.size())));
}
// ---- end of prototype ----

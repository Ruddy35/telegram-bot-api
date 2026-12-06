// Cold-record codec for FileNode (design-tl-minimal).
// In production these are private static members of FileManager (a friend of FileNode) in FileManager.cpp;
// here they are free functions, and the harness opens only FileManager.h's own classes to emulate that friendship.
// FullRemoteFileLocation, PhotoSizeSource, FileEncryptionKey and DcId are used only through their public API.
//
// A record is "uint32 length + TL dump": every FileNode member that can be non-default on an idle node is written
// with TDLib's own store() (locations) or plain TL scalars, each optional part behind a presence flag that depends
// only on that member. Members that cold_can_spill() requires to be default are not written.

static constexpr int32 COLD_DEFAULT_REMOTE_STATE = 4 | (1 << 8) | (1 << 16);  // FromServer, alive, priority 1

// all members that are not written must have their default value; also excludes the TL crash cases
static bool cold_can_spill(const FileNode &n) {
  if (n.upload_id_ != 0 || n.download_id_ != 0 || n.generate_id_ != 0 || n.remote_.partial != nullptr ||
      n.local_.type() == LocalFileLocation::Type::Partial || !n.encryption_key_.empty() ||
      n.encryption_key_.is_secret() || n.encryption_key_.is_secure() || n.pmc_id_.get() != 0 ||
      !(n.upload_pause_ == FileUploadId()) || n.upload_priority_ != 0 || n.download_priority_ != 0 ||
      n.generate_priority_ != 0 || n.generate_download_priority_ != 0 || n.generate_upload_priority_ != 0 ||
      n.is_download_started_ || n.generate_was_update_ || n.upload_was_update_file_reference_ ||
      n.download_was_update_file_reference_ || n.main_file_id_.get_remote() != 0) {
    return false;
  }
  for (auto file_id : n.file_ids_) {
    if (file_id.get_remote() != 0) {
      return false;
    }
  }
  if (n.remote_.full) {
    const auto &location = n.remote_.full.value();
    if (!location.is_web() && location.get_dc_id().is_external()) {
      return false;  // DcId::is_external_ is not serialized and has no setter
    }
    if (location.is_photo()) {
      auto type = location.get_source().get_type("cold_can_spill");
      if (type == PhotoSizeSource::Type::Legacy || type == PhotoSizeSource::Type::StickerSetThumbnail) {
        return false;  // store(Legacy) is UNREACHABLE; a current-version parse rejects both
      }
    }
  }
  return true;
}

template <class StorerT>
static void cold_store(const FileNode &n, StorerT &storer) {
  using td::store;
  static const double DEFAULT_REUPLOAD_TIME = -1e10;
  bool has_local = n.local_.type() == LocalFileLocation::Type::Full;
  bool has_remote = static_cast<bool>(n.remote_.full);
  bool has_generate = n.generate_ != nullptr;
  bool invalid_file_reference = has_remote && !n.remote_.full.value().has_file_reference();
  bool has_expected_size = n.expected_size_ != 0;
  bool has_remote_name = !n.remote_name_.empty();
  Slice name_to_store = n.remote_name_;
  bool name_has_id_prefix = false;
  if (has_remote_name && has_remote) {
    const auto &L = n.remote_.full.value();
    if (!L.is_web() && (L.is_common() || L.is_photo())) {
      auto ids = std::to_string(static_cast<uint64>(L.is_common() ? L.common().id_ : L.photo().id_));
      if (n.remote_name_.size() >= ids.size() && n.remote_name_.compare(0, ids.size(), ids) == 0) {
        name_has_id_prefix = true;
        name_to_store = Slice(n.remote_name_).substr(ids.size());
      }
    }
  }
  bool has_url = !n.url_.empty();
  bool has_owner = n.owner_dialog_id_ != DialogId();
  bool has_file_ids = n.file_ids_.size() != 1 || n.file_ids_[0] != n.main_file_id_;
  bool has_download_state = n.download_offset_ != 0 || n.private_download_limit_ != 0;
  bool has_ready_prefix_size = n.local_ready_prefix_size_ != 0;
  bool has_reupload_time =
      std::memcmp(&n.last_successful_force_reupload_time_, &DEFAULT_REUPLOAD_TIME, sizeof(double)) != 0;
  int32 state = static_cast<uint8>(n.remote_.full_source) | (static_cast<int32>(n.remote_.is_full_alive) << 8) |
                (static_cast<uint8>(n.main_file_id_priority_) << 16);
  bool has_state = state != (has_remote ? COLD_DEFAULT_REMOTE_STATE : 0);
  BEGIN_STORE_FLAGS();
  STORE_FLAG(has_local);
  STORE_FLAG(has_remote);
  STORE_FLAG(has_generate);
  STORE_FLAG(invalid_file_reference);
  STORE_FLAG(has_expected_size);
  STORE_FLAG(has_remote_name);
  STORE_FLAG(has_url);
  STORE_FLAG(has_owner);
  STORE_FLAG(has_file_ids);
  STORE_FLAG(has_download_state);
  STORE_FLAG(has_ready_prefix_size);
  STORE_FLAG(has_reupload_time);
  STORE_FLAG(has_state);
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
  STORE_FLAG(name_has_id_prefix);
  END_STORE_FLAGS();
  if (has_local) {
    store(n.local_.full(), storer);
  }
  if (has_remote) {
    store(n.remote_.full.value(), storer);  // writes the file reference raw, including "#"
  }
  if (has_generate) {
    store(*n.generate_, storer);
  }
  store(n.size_, storer);
  if (has_expected_size) {
    store(n.expected_size_, storer);
  }
  if (has_remote_name) {
    store(name_to_store, storer);
  }
  if (has_url) {
    store(n.url_, storer);
  }
  if (has_owner) {
    store(n.owner_dialog_id_, storer);
  }
  store(n.main_file_id_.get(), storer);
  if (has_file_ids) {
    store(narrow_cast<int32>(n.file_ids_.size()), storer);
    for (auto file_id : n.file_ids_) {
      store(file_id.get(), storer);
    }
  }
  if (has_download_state) {
    store(n.download_offset_, storer);
    store(n.private_download_limit_, storer);
  }
  if (has_ready_prefix_size) {
    store(n.local_ready_prefix_size_, storer);
  }
  if (has_reupload_time) {
    store(n.last_successful_force_reupload_time_, storer);
  }
  if (has_state) {
    store(state, storer);
  }
}

// returns a malloc'ed "uint32 length + TL dump" buffer (malloc alignment leaves bit 0 free for the slot tag)
static char *cold_encode(const FileNode &n) {
  TlStorerCalcLength calc;
  cold_store(n, calc);
  auto length = calc.get_length();
  auto *record = static_cast<char *>(std::malloc(sizeof(uint32) + length));
  if (record == nullptr) {
    return nullptr;
  }
  auto length32 = narrow_cast<uint32>(length);
  std::memcpy(record, &length32, sizeof(uint32));
  TlStorerUnsafe storer(reinterpret_cast<unsigned char *>(record + sizeof(uint32)));
  cold_store(n, storer);
  CHECK(storer.get_buf() == reinterpret_cast<unsigned char *>(record + sizeof(uint32) + length));
  return record;
}

static Slice cold_record_data(const char *record) {
  uint32 length;
  std::memcpy(&length, record, sizeof(uint32));
  return Slice(record + sizeof(uint32), length);
}

// returns nullptr on any parse error, including unconsumed bytes; never constructs from partly parsed data
static unique_ptr<FileNode> cold_decode(Slice data) {
  using td::parse;
  log_event::WithVersion<TlParser> parser(data);
  parser.set_version(static_cast<int32>(Version::Next) - 1);
  bool has_local, has_remote, has_generate, invalid_file_reference, has_expected_size, has_remote_name, has_url,
      has_owner, has_file_ids, has_download_state, has_ready_prefix_size, has_reupload_time, has_state, is_download_offset_dirty,
      is_download_limit_dirty, get_by_hash, can_search_locally, need_reload_photo, need_load_from_pmc,
      pmc_changed_flag, info_changed_flag, upload_prefer_small, ignore_download_limit;
  BEGIN_PARSE_FLAGS();
  PARSE_FLAG(has_local);
  PARSE_FLAG(has_remote);
  PARSE_FLAG(has_generate);
  PARSE_FLAG(invalid_file_reference);
  PARSE_FLAG(has_expected_size);
  PARSE_FLAG(has_remote_name);
  PARSE_FLAG(has_url);
  PARSE_FLAG(has_owner);
  PARSE_FLAG(has_file_ids);
  PARSE_FLAG(has_download_state);
  PARSE_FLAG(has_ready_prefix_size);
  PARSE_FLAG(has_reupload_time);
  PARSE_FLAG(has_state);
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
  if (has_local) {
    FullLocalFileLocation full_local;
    parse(full_local, parser);
    local = LocalFileLocation(std::move(full_local));
  }
  NewRemoteFileLocation remote;
  if (has_remote) {
    FullRemoteFileLocation full_remote;
    parse(full_remote, parser);  // TDLib's own parse: no public constructor, no get_file_type for FullLegacy
    if (invalid_file_reference) {
      full_remote.delete_file_reference(Slice());  // parse turned "#" into ""; this sets "#" again
    }
    remote.full = std::move(full_remote);
  }
  unique_ptr<FullGenerateFileLocation> generate;
  if (has_generate) {
    generate = td::make_unique<FullGenerateFileLocation>();
    parse(*generate, parser);
  }
  int64 size;
  int64 expected_size = 0;
  parse(size, parser);
  if (has_expected_size) {
    parse(expected_size, parser);
  }
  string remote_name;
  string url;
  if (has_remote_name) {
    parse(remote_name, parser);
  }
  if (has_url) {
    parse(url, parser);
  }
  DialogId owner_dialog_id;
  if (has_owner) {
    parse(owner_dialog_id, parser);
  }
  int32 main_file_id;
  parse(main_file_id, parser);
  vector<FileId> file_ids;
  if (has_file_ids) {
    int32 count;
    parse(count, parser);
    for (int32 i = 0; i < count && parser.get_error() == nullptr; i++) {
      int32 file_id;
      parse(file_id, parser);
      file_ids.push_back(FileId(file_id, 0));
    }
  }
  int64 download_offset = 0;
  int64 download_limit = 0;
  int64 ready_prefix_size = 0;
  if (has_download_state) {
    parse(download_offset, parser);
    parse(download_limit, parser);
  }
  if (has_ready_prefix_size) {
    parse(ready_prefix_size, parser);
  }
  double reupload_time = -1e10;
  if (has_reupload_time) {
    parse(reupload_time, parser);
  }
  int32 state = has_remote ? COLD_DEFAULT_REMOTE_STATE : 0;
  if (has_state) {
    parse(state, parser);
  }
  parser.fetch_end();
  if (parser.get_error() != nullptr) {
    return nullptr;
  }
  auto node = td::make_unique<FileNode>(std::move(local), std::move(remote), std::move(generate), size, expected_size,
                                    std::move(remote_name), std::move(url), owner_dialog_id, FileEncryptionKey(),
                                    FileId(main_file_id, 0), static_cast<int8>(static_cast<uint8>(state >> 16)));
  node->remote_.full_source = static_cast<FileLocationSource>(static_cast<int8>(state & 255));
  node->remote_.is_full_alive = ((state >> 8) & 255) != 0;
  if (has_file_ids) {
    node->file_ids_ = std::move(file_ids);
  }
  node->download_offset_ = download_offset;
  node->private_download_limit_ = download_limit;
  node->local_ready_prefix_size_ = ready_prefix_size;
  node->last_successful_force_reupload_time_ = reupload_time;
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

// verify-on-spill: the record must decode, and the decoded node must dump to exactly the same bytes
static bool cold_verify(const char *record, string &scratch) {
  auto data = cold_record_data(record);
  auto node = cold_decode(data);
  if (node == nullptr) {
    return false;
  }
  TlStorerCalcLength calc;
  cold_store(*node, calc);
  if (calc.get_length() != data.size()) {
    return false;
  }
  scratch.resize(data.size());
  TlStorerUnsafe storer(MutableSlice(scratch).ubegin());
  cold_store(*node, storer);
  return Slice(scratch) == data;
}

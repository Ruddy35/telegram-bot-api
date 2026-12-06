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


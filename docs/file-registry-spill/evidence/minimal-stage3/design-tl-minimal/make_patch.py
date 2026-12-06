#!/usr/bin/env python3
# Builds copies of FileManager.h / FileManager.cpp (src-pr3 baseline) with the minimal Stage 3 ("design-tl-minimal")
# under overlay/, and writes minimal.diff. Never touches src-pr3.
import os
import re
import subprocess
import sys

S = '$SCRATCH'
SRC = S + '/src-pr3/td/td/telegram/files'
W = S + '/minspill/design-tl-minimal'
OUT = W + '/overlay/td/telegram/files'
os.makedirs(OUT, exist_ok=True)


def sub1(text, old, new):
    assert text.count(old) == 1, (old, text.count(old))
    return text.replace(old, new)


h = open(SRC + '/FileManager.h').read()
cpp = open(SRC + '/FileManager.cpp').read()

# ---------------- FileManager.h ----------------
h = sub1(h, '#include <atomic>\n', '#include <atomic>\n#include <cstdint>\n#include <cstdlib>\n')
h = sub1(h, '''  bool ignore_download_limit_{false};
''', '''  bool ignore_download_limit_{false};

  uint32 last_access_ = 0;  // FileManager's access epoch at the last access to the node; fits in the tail padding
''')
h = sub1(h, '''class FileManager;

class FileNodePtr {''', '''// a slot of FileManager::file_nodes_: empty, a hot FileNode (bit 0 is clear) or a malloc'ed cold record (bit 0 is set)
class FileNodeSlot {
 public:
  FileNodeSlot() = default;
  FileNodeSlot(std::nullptr_t) {
  }
  FileNodeSlot(const FileNodeSlot &) = delete;
  FileNodeSlot &operator=(const FileNodeSlot &) = delete;
  FileNodeSlot(FileNodeSlot &&other) noexcept : value_(other.value_) {
    other.value_ = 0;
  }
  FileNodeSlot &operator=(FileNodeSlot &&) = delete;
  ~FileNodeSlot() {
    reset();
  }

  FileNodeSlot &operator=(unique_ptr<FileNode> node) {
    reset();
    value_ = reinterpret_cast<std::uintptr_t>(node.release());
    return *this;
  }
  FileNodeSlot &operator=(std::nullptr_t) {
    reset();
    return *this;
  }
  FileNode *operator->() const {
    auto *node = get_hot();
    CHECK(node != nullptr);
    return node;
  }

  bool is_cold() const {
    return (value_ & 1) != 0;
  }
  FileNode *get_hot() const {
    return is_cold() ? nullptr : reinterpret_cast<FileNode *>(value_);
  }
  const char *get_cold() const {
    return is_cold() ? reinterpret_cast<const char *>(value_ - 1) : nullptr;
  }
  void set_cold(char *record) {  // takes the record and deletes the hot node
    CHECK(record != nullptr && (reinterpret_cast<std::uintptr_t>(record) & 1) == 0);
    reset();
    value_ = reinterpret_cast<std::uintptr_t>(record) | 1;
  }

 private:
  std::uintptr_t value_ = 0;

  void reset() {
    if (is_cold()) {
      std::free(reinterpret_cast<void *>(value_ - 1));
    } else {
      delete reinterpret_cast<FileNode *>(value_);
    }
    value_ = 0;
  }
};

class FileManager;

class FileNodePtr {''')
h = sub1(h, '  WaitFreeVector<unique_ptr<FileNode>> file_nodes_;\n', '  WaitFreeVector<FileNodeSlot> file_nodes_;\n')
h = sub1(h, '''  int file_node_size_warning_exp_ = 10;
''', '''  int file_node_size_warning_exp_ = 10;

  struct ColdState {
    uint32 access_epoch = 1;        // incremented every COLD_EPOCH_DURATION; stored in FileNode::last_access_
    uint32 spill_delay_epochs = 0;  // 0 if spilling is disabled
    FileNodeId spill_cursor = 0;    // the next slot of the current pass, or 0
    double next_epoch_at = 0.0;
    double spill_retry_delay = 0.0;
    int64 cold_nodes = 0;
    int64 cold_bytes = 0;
    int64 spills = 0;
    int64 restores = 0;
    int64 verify_failures = 0;
    string scratch;
  };
  ColdState cold_;
''')
h = sub1(h, '''  FileNode *get_file_node_raw(FileId file_id, FileNodeId *file_node_id = nullptr);
''', '''  FileNode *get_file_node_raw(FileId file_id, FileNodeId *file_node_id = nullptr);

  static bool can_spill_file_node(const FileNode &node);
  template <class StorerT>
  static void store_cold_file_node(const FileNode &node, StorerT &storer);
  static char *encode_cold_file_node(const FileNode &node);
  static Slice get_cold_record_data(const char *record);
  static unique_ptr<FileNode> decode_cold_file_node(Slice data);
  static bool verify_cold_file_node(const char *record, string &scratch);
  void run_spill_slice(double now);
  void spill_file_node(FileNodeSlot &slot);
  FileNode *restore_file_node(FileNodeSlot &slot);
''')
h = sub1(h, '''  void hangup() final;
  void tear_down() final;

  friend class FileNodePtr;''', '''  void timeout_expired() final;
  void hangup() final;
  void tear_down() final;

  friend class FileNodePtr;''')

# ---------------- FileManager.cpp ----------------
cpp = sub1(cpp, '#include "td/utils/PathView.h"\n', '#include "td/utils/PathView.h"\n#include "td/utils/port/thread_local.h"\n')
cpp = sub1(cpp, '''namespace {
constexpr int64 MAX_FILE_SIZE = static_cast<int64>(4000) << 20;  // 4000MB
}  // namespace
''', '''namespace {
constexpr int64 MAX_FILE_SIZE = static_cast<int64>(4000) << 20;  // 4000MB

#ifndef COLD_EPOCH_SECONDS
#define COLD_EPOCH_SECONDS 60
#endif
constexpr double COLD_EPOCH_DURATION = COLD_EPOCH_SECONDS;
constexpr int32 COLD_DEFAULT_REMOTE_STATE = 4 | (1 << 8) | (1 << 16);  // FromServer, alive, main priority 1
// all FileManagers of a TDLib thread together spill for at most SPILL_BUDGET seconds per SPILL_WINDOW
constexpr double SPILL_WINDOW = 0.025;
constexpr double SPILL_BUDGET = 0.00025;
TD_THREAD_LOCAL double spill_window_end;
TD_THREAD_LOCAL double spill_window_used;
}  // namespace
''')

codec = open(W + '/cold_codec.inc').read()
codec = codec[codec.index('// all members that are not written'):]
codec = codec.replace('static constexpr int32 COLD_DEFAULT_REMOTE_STATE = 4 | (1 << 8) | (1 << 16);  // FromServer, alive, priority 1\n\n', '')
codec = codec.replace('static bool cold_can_spill(const FileNode &n) {', 'bool FileManager::can_spill_file_node(const FileNode &n) {')
codec = codec.replace('get_type("cold_can_spill")', 'get_type("can_spill_file_node")')
codec = codec.replace('template <class StorerT>\nstatic void cold_store(const FileNode &n, StorerT &storer) {',
                      'template <class StorerT>\nvoid FileManager::store_cold_file_node(const FileNode &n, StorerT &storer) {')
codec = codec.replace('static char *cold_encode(const FileNode &n) {', 'char *FileManager::encode_cold_file_node(const FileNode &n) {')
codec = codec.replace('static Slice cold_record_data(const char *record) {', 'Slice FileManager::get_cold_record_data(const char *record) {')
codec = codec.replace('static unique_ptr<FileNode> cold_decode(Slice data) {', 'unique_ptr<FileNode> FileManager::decode_cold_file_node(Slice data) {')
codec = codec.replace('static bool cold_verify(const char *record, string &scratch) {', 'bool FileManager::verify_cold_file_node(const char *record, string &scratch) {')
codec = re.sub(r'\bcold_store\(', 'store_cold_file_node(', codec)
codec = re.sub(r'\bcold_record_data\(', 'get_cold_record_data(', codec)
codec = re.sub(r'\bcold_decode\(', 'decode_cold_file_node(', codec)

runtime = '''
void FileManager::timeout_expired() {
  if (is_closed_) {
    return;
  }
  auto now = Time::now();
  if (now >= cold_.next_epoch_at) {
    cold_.access_epoch++;
    cold_.next_epoch_at = now + COLD_EPOCH_DURATION;
    int64 delay = file_db_ == nullptr && !context_->keep_exact_remote_location()
                      ? G()->get_option_integer("xfile_spill_delay")
                      : 0;
    cold_.spill_delay_epochs =
        delay <= 0 ? 0
                   : static_cast<uint32>(std::ceil(static_cast<double>(clamp(delay, static_cast<int64>(COLD_EPOCH_SECONDS),
                                                                             static_cast<int64>(30 * 86400))) /
                                                   COLD_EPOCH_DURATION));
    if (cold_.spill_delay_epochs == 0) {
      cold_.spill_cursor = 0;
    } else if (cold_.spill_cursor == 0) {
      cold_.spill_cursor = 1;  // start a pass over all nodes
    }
  }
  if (cold_.spill_cursor != 0) {
    run_spill_slice(now);
  }
  set_timeout_at(cold_.spill_cursor != 0 ? now + cold_.spill_retry_delay : cold_.next_epoch_at);
}

void FileManager::run_spill_slice(double now) {
  if (now >= spill_window_end) {
    spill_window_end = now + SPILL_WINDOW;
    spill_window_used = 0.0;
  }
  if (spill_window_used >= SPILL_BUDGET) {  // other FileManagers of the thread have used the budget
    cold_.spill_retry_delay = td::min(td::max(2 * cold_.spill_retry_delay, SPILL_WINDOW), 1.0);
    return;
  }
  cold_.spill_retry_delay = SPILL_WINDOW;
  auto deadline = now + (SPILL_BUDGET - spill_window_used);
  auto end = static_cast<FileNodeId>(file_nodes_.size());
  int32 work = 0;
  while (cold_.spill_cursor < end) {
    auto &slot = file_nodes_[cold_.spill_cursor++];
    auto *node = slot.get_hot();
    if (node != nullptr) {
      if (node->last_access_ == 0) {
        node->last_access_ = cold_.access_epoch;  // the node wasn't accessed since its creation
      } else if (cold_.access_epoch - node->last_access_ >= cold_.spill_delay_epochs && can_spill_file_node(*node)) {
        spill_file_node(slot);
        work += 16;
      }
    }
    if (++work >= 64) {
      work = 0;
      if (Time::now() >= deadline) {
        break;
      }
    }
  }
  if (cold_.spill_cursor >= end) {
    cold_.spill_cursor = 0;  // the pass is finished; the next one starts in the next epoch
  }
  spill_window_used += Time::now() - now;
}

void FileManager::spill_file_node(FileNodeSlot &slot) {
  auto *node = slot.get_hot();
  auto *record = encode_cold_file_node(*node);
  if (record == nullptr) {
    return;
  }
  if (!verify_cold_file_node(record, cold_.scratch)) {
    std::free(record);
    node->last_access_ = cold_.access_epoch;  // try again after the delay
    LOG_IF(ERROR, cold_.verify_failures < 10) << "Failed to verify cold record of file " << node->main_file_id_;
    cold_.verify_failures++;
    return;
  }
  cold_.cold_nodes++;
  cold_.cold_bytes += static_cast<int64>(sizeof(uint32) + get_cold_record_data(record).size());
  cold_.spills++;
  slot.set_cold(record);
}

FileNode *FileManager::restore_file_node(FileNodeSlot &slot) {
  auto data = get_cold_record_data(slot.get_cold());
  auto node = decode_cold_file_node(data);
  LOG_CHECK(node != nullptr) << "Failed to restore a file node";  // the same bytes were decoded and verified at spill
  cold_.cold_nodes--;
  cold_.cold_bytes -= static_cast<int64>(sizeof(uint32) + data.size());
  cold_.restores++;
  auto *result = node.get();
  slot = std::move(node);
  return result;
}
'''

cpp = sub1(cpp, '''FileManager::~FileManager() {''', codec + runtime + '''
FileManager::~FileManager() {''')
cpp = sub1(cpp, '''      "FileGenerateManager", G()->get_slow_net_scheduler_id(), context_->create_reference());
}
''', '''      "FileGenerateManager", G()->get_slow_net_scheduler_id(), context_->create_reference());
  cold_.next_epoch_at = Time::now() + COLD_EPOCH_DURATION;
  set_timeout_at(cold_.next_epoch_at);
}
''')
cpp = sub1(cpp, '''  if (file_node_id != nullptr) {
    *file_node_id = node_id;
  }
  return file_nodes_[node_id].get();
}''', '''  if (file_node_id != nullptr) {
    *file_node_id = node_id;
  }
  auto &slot = file_nodes_[node_id];
  auto *node = slot.is_cold() ? restore_file_node(slot) : slot.get_hot();
  if (node != nullptr) {
    node->last_access_ = cold_.access_epoch;
  }
  return node;
}''')

open(OUT + '/FileManager.h', 'w').write(h)
open(OUT + '/FileManager.cpp', 'w').write(cpp)
d = subprocess.run(['diff', '-u', SRC + '/FileManager.h', OUT + '/FileManager.h'], capture_output=True, text=True).stdout
d += subprocess.run(['diff', '-u', SRC + '/FileManager.cpp', OUT + '/FileManager.cpp'], capture_output=True, text=True).stdout
open(W + '/minimal.diff', 'w').write(d)
for name in ['FileManager.h', 'FileManager.cpp']:
    dd = subprocess.run(['diff', SRC + '/' + name, OUT + '/' + name], capture_output=True, text=True).stdout
    added = [l for l in dd.splitlines() if l.startswith('> ')]
    removed = [l for l in dd.splitlines() if l.startswith('< ')]
    nonblank = [l for l in added if l[2:].strip()]
    print('%s: +%d -%d lines (%d non-blank added)' % (name, len(added), len(removed), len(nonblank)))

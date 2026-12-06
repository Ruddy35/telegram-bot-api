# revise: applies the critic fixes to a copy of design-tl-minimal/overlay (production shape)
import sys
R = sys.argv[1]
h = R + '/overlay/td/telegram/files/FileManager.h'
c = R + '/overlay/td/telegram/files/FileManager.cpp'
H = open(h).read(); C = open(c).read()
def rep(s, old, new, cnt=1):
    assert s.count(old) == cnt, (old, s.count(old))
    return s.replace(old, new)
# test seam (D-19)
H = rep(H, '  friend class FileView;\n  friend class FileManager;\n', '  friend class FileView;\n  friend class FileManager;\n  friend class FileManagerTestAccess;\n')
H = rep(H, '  friend class Requests;  // for getMemoryObjectCounts\n', '  friend class Requests;  // for getMemoryObjectCounts\n  friend class FileManagerTestAccess;\n')
# ColdState: fixed epoch, per-pass gauges, owner scheduler
H = rep(H, '''    double next_epoch_at = 0.0;
    double spill_retry_delay = 0.0;
''', '''    double epoch_duration = 60.0;  // fixed for the lifetime of the instance
    double next_epoch_at = 0.0;
    double spill_retry_delay = 0.0;
    Scheduler *owner = nullptr;
    int64 pass_hot = 0;  // the current pass
    int64 pass_idle_ineligible = 0;
    int64 hot_nodes = 0;  // the last full pass
    int64 idle_ineligible_nodes = 0;
''')
H = rep(H, '    uint32 access_epoch = 1;        // incremented every COLD_EPOCH_DURATION; stored in FileNode::last_access_\n', '    uint32 access_epoch = 1;        // incremented every epoch_duration; stored in FileNode::last_access_\n')
H = rep(H, '  void spill_file_node(FileNodeSlot &slot);\n', '  bool spill_file_node(FileNodeSlot &slot);\n')
# FM.cpp
C = rep(C, '#include "td/utils/port/Stat.h"\n', '#include "td/utils/port/Stat.h"\n#include "td/utils/Random.h"\n')
C = rep(C, '''#ifndef COLD_EPOCH_SECONDS
#define COLD_EPOCH_SECONDS 60
#endif
constexpr double COLD_EPOCH_DURATION = COLD_EPOCH_SECONDS;
''', '''constexpr double COLD_MAX_EPOCH_DURATION = 60.0;
constexpr double COLD_MAX_RETRY_DELAY = 16.0;
constexpr size_t COLD_MAX_RECORD_SIZE = 16384;  // bounds the time of one spill or restore
''')
C = rep(C, '''TD_THREAD_LOCAL double spill_window_end;
TD_THREAD_LOCAL double spill_window_used;
}  // namespace
''', '''TD_THREAD_LOCAL double spill_window_end;
TD_THREAD_LOCAL double spill_window_used;
TD_THREAD_LOCAL void *volatile spill_probe;  // volatile: the compiler must not elide the malloc/free pair

#if defined(__GLIBCXX__) && (defined(__x86_64__) || defined(__aarch64__)) && _GLIBCXX_USE_CXX11_ABI && !defined(_GLIBCXX_DEBUG)
// a new member of FileNode or of a stored location must be added to store_cold_file_node or to can_spill_file_node
static_assert(sizeof(FileNode) == 464, "FileNode has changed");
static_assert(sizeof(FullRemoteFileLocation) == 112 && sizeof(PhotoSizeSource) == 40 && sizeof(DcId) == 8, "changed");
static_assert(sizeof(FullLocalFileLocation) == 48 && sizeof(FullGenerateFileLocation) == 72, "changed");
#endif
}  // namespace
''')
C = rep(C, '''  cold_.next_epoch_at = Time::now() + COLD_EPOCH_DURATION;
  set_timeout_at(cold_.next_epoch_at);
}
''', '''  auto spill_delay = G()->get_option_integer("xfile_spill_delay");  // options are set before the managers are created
  if (spill_delay > 0) {
    cold_.epoch_duration = clamp(static_cast<double>(spill_delay) / 16.0, 1.0, COLD_MAX_EPOCH_DURATION);
    cold_.owner = Scheduler::instance();
    cold_.next_epoch_at = Time::now() + cold_.epoch_duration * Random::fast(1, 1000) / 1000.0;  // random phase
    set_timeout_at(cold_.next_epoch_at);
  }
}
''')
C = rep(C, '''    if (!location.is_web() && location.get_dc_id().is_external()) {
      return false;  // DcId::is_external_ is not serialized and has no setter
    }
''', '''    if (!location.is_web() && location.get_dc_id().is_external()) {
      return false;  // DcId::is_external_ is not serialized and has no setter
    }
    if (!location.is_web() && static_cast<int32>(location.file_type_) >= MAX_FILE_TYPE) {
      return false;  // is_photo() is UNREACHABLE for FileType::Size and FileType::None
    }
''')
C = rep(C, '''  auto length = calc.get_length();
  auto *record = static_cast<char *>(std::malloc(sizeof(uint32) + length));
''', '''  auto length = calc.get_length();
  if (length > COLD_MAX_RECORD_SIZE) {
    return nullptr;
  }
  auto *record = static_cast<char *>(std::malloc(sizeof(uint32) + length));
''')
C = rep(C, '''    cold_.next_epoch_at = now + COLD_EPOCH_DURATION;
''', '''    cold_.next_epoch_at = now + cold_.epoch_duration;
''')
C = rep(C, '''    cold_.spill_delay_epochs =
        delay <= 0 ? 0
                   : static_cast<uint32>(std::ceil(static_cast<double>(clamp(delay, static_cast<int64>(COLD_EPOCH_SECONDS),
                                                                             static_cast<int64>(30 * 86400))) /
                                                   COLD_EPOCH_DURATION));
''', '''    cold_.spill_delay_epochs =
        delay <= 0 ? 0
                   : static_cast<uint32>(std::ceil(static_cast<double>(td::min(delay, static_cast<int64>(30 * 86400))) /
                                                   cold_.epoch_duration));
''')
C = rep(C, '''    spill_window_used = 0.0;
  }
  if (spill_window_used >= SPILL_BUDGET) {  // other FileManagers of the thread have used the budget
    cold_.spill_retry_delay = td::min(td::max(2 * cold_.spill_retry_delay, SPILL_WINDOW), 1.0);
    return;
  }
  cold_.spill_retry_delay = SPILL_WINDOW;
  auto deadline = now + (SPILL_BUDGET - spill_window_used);
''', '''    spill_window_used = 0.0;  // an overshoot is forgiven: the time is wall-clock and includes preemption
  }
  if (spill_window_used >= SPILL_BUDGET) {  // other FileManagers of the thread have used the budget; back off
    cold_.spill_retry_delay = td::min(td::max(2 * cold_.spill_retry_delay, SPILL_WINDOW), COLD_MAX_RETRY_DELAY) *
                              (1.0 + Random::fast(0, 255) / 1024.0);
    return;
  }
  cold_.spill_retry_delay = SPILL_WINDOW;
  auto deadline = now + (SPILL_BUDGET - spill_window_used);
  // glibc: a large-bin request consolidates the small chunks freed by the previous slice;
  // without it, a later malloc of more than 1032 bytes can block the thread for >100 ms after a long drain
  spill_probe = std::malloc(4096);
  std::free(spill_probe);
''')
C = rep(C, '''      if (node->last_access_ == 0) {
        node->last_access_ = cold_.access_epoch;  // the node wasn't accessed since its creation
      } else if (cold_.access_epoch - node->last_access_ >= cold_.spill_delay_epochs && can_spill_file_node(*node)) {
        spill_file_node(slot);
        work += 16;
      }
''', '''      if (node->last_access_ == 0) {
        node->last_access_ = cold_.access_epoch;  // the node wasn't accessed since its creation
        cold_.pass_hot++;
      } else if (cold_.access_epoch - node->last_access_ < cold_.spill_delay_epochs) {
        cold_.pass_hot++;
      } else if (can_spill_file_node(*node) && spill_file_node(slot)) {
        work += 64;  // check the clock after every spilled record (RV-34)
      } else {
        cold_.pass_hot++;
        cold_.pass_idle_ineligible++;
      }
''')
C = rep(C, '''  if (cold_.spill_cursor >= end) {
    cold_.spill_cursor = 0;  // the pass is finished; the next one starts in the next epoch
  }
''', '''  if (cold_.spill_cursor >= end) {
    cold_.spill_cursor = 0;  // the pass is finished; the next one starts in the next epoch
    cold_.hot_nodes = cold_.pass_hot;
    cold_.idle_ineligible_nodes = cold_.pass_idle_ineligible;
    cold_.pass_hot = cold_.pass_idle_ineligible = 0;
  }
''')
C = rep(C, '''void FileManager::spill_file_node(FileNodeSlot &slot) {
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
''', '''bool FileManager::spill_file_node(FileNodeSlot &slot) {
  auto *node = slot.get_hot();
  auto *record = encode_cold_file_node(*node);
  if (record == nullptr) {  // too big or out of memory
    node->last_access_ = cold_.access_epoch;  // try again after the delay
    return false;
  }
  if (!verify_cold_file_node(record, cold_.scratch)) {
    std::free(record);
    node->last_access_ = cold_.access_epoch;
    LOG_IF(ERROR, cold_.verify_failures < 10) << "Failed to verify cold record of file " << node->main_file_id_;
    cold_.verify_failures++;
    return false;
  }
''')
C = rep(C, '''  cold_.spills++;
  slot.set_cold(record);
}
''', '''  cold_.spills++;
  slot.set_cold(record);
  return true;
}
''')
C = rep(C, '''FileNode *FileManager::restore_file_node(FileNodeSlot &slot) {
  auto data = get_cold_record_data(slot.get_cold());
''', '''FileNode *FileManager::restore_file_node(FileNodeSlot &slot) {
  CHECK(Scheduler::instance() == cold_.owner);
  auto data = get_cold_record_data(slot.get_cold());
''')
open(h, 'w').write(H); open(c, 'w').write(C)
print('ok')

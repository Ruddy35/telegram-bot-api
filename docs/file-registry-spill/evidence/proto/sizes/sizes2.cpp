// Prints sizeof of FileManager-related types in TDLib bc9c263 (Release flags).
#include "td/telegram/DialogId.h"
#include "td/telegram/files/FileDbId.h"
#include "td/telegram/files/FileDownloadManager.h"
#include "td/telegram/files/FileEncryptionKey.h"
#include "td/telegram/files/FileGenerateManager.h"
#include "td/telegram/files/FileId.h"
#include "td/telegram/files/FileLoaderUtils.h"
#include "td/telegram/files/FileLoadManager.h"
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileSourceId.h"
#include "td/telegram/files/FileType.h"
#include "td/telegram/files/FileUploadId.h"
#include "td/telegram/files/FileUploadManager.h"
#include "td/telegram/InputMedia.h"
#include "td/telegram/Location.h"
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/td_api.h"
#include "td/telegram/telegram_api.h"
#include "td/actor/actor.h"
#include "td/utils/buffer.h"
#include "td/utils/common.h"
#include "td/utils/Container.h"
#include "td/utils/Enumerator.h"
#include "td/utils/FlatHashMap.h"
#include "td/utils/FlatHashSet.h"
#include "td/utils/logging.h"
#include "td/utils/optional.h"
#include "td/utils/Promise.h"
#include "td/utils/Slice.h"
#include "td/utils/Status.h"
#include "td/utils/StringBuilder.h"
#include "td/utils/WaitFreeHashMap.h"
#include "td/utils/WaitFreeVector.h"
#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <utility>
#include "td/telegram/files/FileData.h"
#include <cstdio>
#include <cstddef>
#define private public
#define protected public
#include "td/telegram/files/FileManager.h"
#undef private
#undef protected
using namespace td;
#define P(T) std::printf("%-46s %4zu\n", #T, sizeof(T))
int main() {
  P(FileNode);
  P(FileManager::FileIdInfo);
  P(FileManager::RemoteInfo);
  P(LocalFileLocation);
  P(FullLocalFileLocation);
  P(PartialLocalFileLocation);
  P(NewRemoteFileLocation);
  P(optional<FullRemoteFileLocation>);
  P(FullRemoteFileLocation);
  P(PartialRemoteFileLocation);
  P(RemoteFileLocation);
  P(PhotoRemoteFileLocation);
  P(CommonRemoteFileLocation);
  P(WebRemoteFileLocation);
  P(PhotoSizeSource);
  P(FullGenerateFileLocation);
  P(FileEncryptionKey);
  P(FileData);
  P(std::string);
  P(vector<FileId>);
  P(FileId);
  P(FileDbId);
  P(DialogId);
  P(FileUploadId);
  P(FileManager);
  // std::map node = 32 byte rb header + value_type
  std::printf("%-46s %4zu\n", "map<FullRemote,FileId> node (32+value)", 32 + sizeof(std::pair<const FullRemoteFileLocation, FileId>));
  std::printf("%-46s %4zu\n", "map<FullLocal,FileId> node (32+value)", 32 + sizeof(std::pair<const FullLocalFileLocation, FileId>));
  std::printf("%-46s %4zu\n", "map<FullGenerate,FileId> node (32+value)", 32 + sizeof(std::pair<const FullGenerateFileLocation, FileId>));
  std::printf("offsetof FileNode::remote_ %zu, generate_ %zu, size_ %zu, remote_name_ %zu, url_ %zu, owner %zu, key %zu, pmc %zu, file_ids_ %zu, main_file_id_ %zu, last_force %zu, upload_pause_ %zu\n",
     offsetof(FileNode, remote_), offsetof(FileNode, generate_), offsetof(FileNode, size_), offsetof(FileNode, remote_name_), offsetof(FileNode, url_), offsetof(FileNode, owner_dialog_id_), offsetof(FileNode, encryption_key_), offsetof(FileNode, pmc_id_), offsetof(FileNode, file_ids_), offsetof(FileNode, main_file_id_), offsetof(FileNode, last_successful_force_reupload_time_), offsetof(FileNode, upload_pause_));
  std::printf("offsetof FileNode::ignore_download_limit_ %zu (sizeof %zu, alignof %zu); FileIdInfo: node_id_ %zu file_info_ %zu pin_flag_ %zu\n", offsetof(FileNode, ignore_download_limit_), sizeof(FileNode), alignof(FileNode), offsetof(FileManager::FileIdInfo, node_id_), offsetof(FileManager::FileIdInfo, file_info_), offsetof(FileManager::FileIdInfo, pin_flag_));
  return 0;
}

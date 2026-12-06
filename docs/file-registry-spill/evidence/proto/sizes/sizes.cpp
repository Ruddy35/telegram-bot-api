// Prints sizeof of FileManager-related types in TDLib bc9c263 (Release flags).
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <set>
#include <atomic>
#include <utility>
#include <functional>
#include <cstdio>
#include <unordered_map>
#include <tuple>
#include <array>
#include <limits>
#define private public
#define protected public
#include "td/telegram/files/FileManager.h"
#include "td/telegram/files/FileData.h"
#include "td/telegram/PhotoSizeSource.h"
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
  return 0;
}

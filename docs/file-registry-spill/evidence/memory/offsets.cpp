// Prints FileNode member offsets using the legal explicit-instantiation member-pointer access trick.
#include "td/telegram/files/FileManager.h"
#include <cstdio>
using namespace td;
template <class Tag, typename Tag::type M>
struct Rob { friend typename Tag::type get(Tag) { return M; } };
#define ROB(Cls, mem, T) \
  struct Tag_##mem { using type = T Cls::*; friend type get(Tag_##mem); }; \
  template struct Rob<Tag_##mem, &Cls::mem>;
ROB(FileNode, local_, LocalFileLocation)
ROB(FileNode, upload_id_, FileUploadManager::QueryId)
ROB(FileNode, download_offset_, int64)
ROB(FileNode, remote_, NewRemoteFileLocation)
ROB(FileNode, download_id_, FileDownloadManager::QueryId)
ROB(FileNode, generate_, unique_ptr<FullGenerateFileLocation>)
ROB(FileNode, size_, int64)
ROB(FileNode, remote_name_, string)
ROB(FileNode, url_, string)
ROB(FileNode, owner_dialog_id_, DialogId)
ROB(FileNode, encryption_key_, FileEncryptionKey)
ROB(FileNode, pmc_id_, FileDbId)
ROB(FileNode, file_ids_, vector<FileId>)
ROB(FileNode, main_file_id_, FileId)
ROB(FileNode, last_successful_force_reupload_time_, double)
ROB(FileNode, upload_pause_, FileUploadId)
ROB(FileNode, upload_priority_, int8)
ROB(FileNode, ignore_download_limit_, bool)
alignas(FileNode) static char buf[sizeof(FileNode)];
#define O(m, T) { auto *n = reinterpret_cast<FileNode *>(buf); auto mp = get(Tag_##m{}); \
  std::printf("%-40s off %3zu size %3zu\n", #m, (size_t)(reinterpret_cast<char *>(&(n->*mp)) - buf), sizeof(T)); }
int main() {
  O(local_, LocalFileLocation) O(upload_id_, int64) O(download_offset_, int64) O(remote_, NewRemoteFileLocation)
  O(download_id_, int64) O(generate_, void*) O(size_, int64) O(remote_name_, string) O(url_, string)
  O(owner_dialog_id_, DialogId) O(encryption_key_, FileEncryptionKey) O(pmc_id_, FileDbId) O(file_ids_, vector<FileId>)
  O(main_file_id_, FileId) O(last_successful_force_reupload_time_, double) O(upload_pause_, FileUploadId)
  O(upload_priority_, int8) O(ignore_download_limit_, bool)
  std::printf("sizeof(FileNode)=%zu sizeof(FileDownloadManager::QueryId)=%zu sizeof(FileUploadManager::QueryId)=%zu sizeof(FileGenerateManager::QueryId)=%zu\n",
              sizeof(FileNode), sizeof(FileDownloadManager::QueryId), sizeof(FileUploadManager::QueryId), sizeof(FileGenerateManager::QueryId));
}

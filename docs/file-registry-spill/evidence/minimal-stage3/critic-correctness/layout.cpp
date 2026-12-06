#include <cstddef>
#include <cstdio>
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileEncryptionKey.h"
#include "td/telegram/net/DcId.h"
#include "td/telegram/PhotoSizeSource.h"
#define private public
#include "td/telegram/files/FileManager.h"
#undef private
using namespace td;
int main() {
  alignas(FileNode) static char buf[sizeof(FileNode)];
  FileNode *n = reinterpret_cast<FileNode *>(buf);
  auto off = [&](const void *p) { return (size_t)((const char *)p - buf); };
  std::printf("sizeof(FileNode)=%zu alignof=%zu\n", sizeof(FileNode), alignof(FileNode));
  std::printf("main_file_id_priority_ @%zu ignore_download_limit_ @%zu upload_pause_ @%zu last_reupload @%zu\n",
              off(&n->main_file_id_priority_), off(&n->ignore_download_limit_), off(&n->upload_pause_),
              off(&n->last_successful_force_reupload_time_));
#ifdef HAS_LA
  std::printf("last_access_ @%zu\n", off(&n->last_access_));
#endif
  std::printf("sizeof FullRemote=%zu DcId=%zu PhotoSizeSource=%zu FullLocal=%zu FullGen=%zu NewRemote=%zu Local=%zu FEK=%zu FileUploadId=%zu\n",
              sizeof(FullRemoteFileLocation), sizeof(DcId), sizeof(PhotoSizeSource), sizeof(FullLocalFileLocation),
              sizeof(FullGenerateFileLocation), sizeof(NewRemoteFileLocation), sizeof(LocalFileLocation), sizeof(FileEncryptionKey), sizeof(FileUploadId));
}

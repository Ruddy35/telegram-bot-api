#include <malloc.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <functional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "td/actor/actor.h"
#include "td/telegram/DialogId.h"
#include "td/telegram/files/FileDbId.h"
#include "td/telegram/files/FileDownloadManager.h"
#include "td/telegram/files/FileEncryptionKey.h"
#include "td/telegram/files/FileGenerateManager.h"
#include "td/telegram/files/FileId.h"
#include "td/telegram/files/FileLoaderUtils.h"
#include "td/telegram/files/FileLoadManager.h"
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileLocation.hpp"
#include "td/telegram/files/FileSourceId.h"
#include "td/telegram/files/FileType.h"
#include "td/telegram/files/FileUploadId.h"
#include "td/telegram/files/FileUploadManager.h"
#include "td/telegram/InputMedia.h"
#include "td/telegram/Location.h"
#include "td/telegram/logevent/LogEvent.h"
#include "td/telegram/net/DcId.h"
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/PhotoSizeSource.hpp"
#include "td/telegram/td_api.h"
#include "td/telegram/telegram_api.h"
#include "td/telegram/Version.h"
#include "td/utils/buffer.h"
#include "td/utils/common.h"
#include "td/utils/Container.h"
#include "td/utils/Enumerator.h"
#include "td/utils/FlatHashMap.h"
#include "td/utils/FlatHashSet.h"
#include "td/utils/logging.h"
#include "td/utils/misc.h"
#include "td/utils/optional.h"
#include "td/utils/Promise.h"
#include "td/utils/Slice.h"
#include "td/utils/Status.h"
#include "td/utils/StringBuilder.h"
#include "td/utils/tl_helpers.h"
#include "td/utils/tl_parsers.h"
#include "td/utils/tl_storers.h"
#include "td/utils/WaitFreeHashMap.h"
#include "td/utils/WaitFreeVector.h"

#define private public
#include "td/telegram/files/FileManager.h"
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

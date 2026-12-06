#include <cstddef>
#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <atomic>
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
#include "td/utils/ObjectPool.h"
#define private public
#include "td/telegram/files/FileManager.h"
#undef private
using td::FileManager;
int main() {
  std::printf("sizeof(FileManager)=%zu remote@%zu local@%zu generate@%zu file_id_info@%zu empty_file_ids@%zu file_nodes@%zu "
              "download_manager@%zu download_queries@%zu is_closed@%zu bad_paths@%zu warn@%zu sizeof(FileNode)=%zu\n",
              sizeof(FileManager), offsetof(FileManager, remote_location_to_file_id_), offsetof(FileManager, local_location_to_file_id_),
              offsetof(FileManager, generate_location_to_file_id_), offsetof(FileManager, file_id_info_),
              offsetof(FileManager, empty_file_ids_), offsetof(FileManager, file_nodes_),
              offsetof(FileManager, file_download_manager_), offsetof(FileManager, download_queries_),
              offsetof(FileManager, is_closed_), offsetof(FileManager, bad_paths_), offsetof(FileManager, file_node_size_warning_exp_), sizeof(td::FileNode));
}

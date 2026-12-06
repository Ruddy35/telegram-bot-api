// ss.cpp -- label savings-measured: Stage 3 (cold RAM tier) ALONE on the fm_mem reference workload.
// Node construction and registry are copied verbatim from spill/memory/fm_mem.cpp (same RNG, same order), so the
// baseline must reproduce runs/default.txt (606.2 MiB). Then cold nodes are replaced by records:
//   --store=malloc : one malloc per record (slot holds the record pointer, tag bit 0)
//   --store=block  : records packed into malloc(4080) slotted blocks (16 B header, u16 offsets), block table 32 B/block
//   --store=none   : only measure record-size distributions of all codecs
// Codecs (real bytes produced from each real FileNode):
//   tl       : the feasibility prototype's TL record of a whole node (proto_record.inc store_node)
//   var      : C2+ grammar with every trick off (absolute ids, literal paths, literal names, no same-as-previous)
//   c1lit    : standalone C2+ record (anchor), files-dir prefix table, literal remote_name (spec v1, D-17)
//   c1canon  : same, remote_name stored as canonical stem + ext code when it has TDLib's canonical form
//   c2p      : C2+ in blocks: chains of 16, SAME_REMOTE / SAME_OWNER, prefix table, literal remote_name (spec v1)
//   c2pcanon : c2p with canonical remote_name (what the spec's 37-49 B estimate implicitly assumes)
//   const:N  : N bytes per record
// `#define private public` is used ONLY in this scratch harness (emulates FileManager's friend access).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <malloc.h>
#include <unistd.h>

#include "td/actor/actor.h"
#include "td/utils/common.h"
#include "td/utils/ObjectPool.h"
#include "td/utils/Variant.h"
#include "td/utils/Container.h"
#include "td/utils/Enumerator.h"
#include "td/utils/FlatHashMap.h"
#include "td/utils/FlatHashSet.h"
#include "td/utils/WaitFreeHashMap.h"
#include "td/utils/WaitFreeVector.h"
#include "td/utils/Promise.h"
#include "td/utils/optional.h"
#include "td/utils/buffer.h"
#include "td/utils/Status.h"
#include "td/utils/algorithm.h"
#include "td/utils/tl_helpers.h"
#include "td/utils/tl_parsers.h"
#include "td/utils/tl_storers.h"
#include "td/telegram/td_api.h"
#include "td/telegram/telegram_api.h"
#define private public
#include "td/telegram/DialogId.h"
#include "td/telegram/files/FileEncryptionKey.h"
#include "td/telegram/files/FileId.h"
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileLocation.hpp"
#include "td/telegram/files/FileType.h"
#include "td/telegram/files/FileUploadId.h"
#include "td/telegram/logevent/LogEvent.h"
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/PhotoSizeSource.hpp"
#include "td/telegram/Version.h"
#include "td/telegram/files/FileManager.h"
#undef private

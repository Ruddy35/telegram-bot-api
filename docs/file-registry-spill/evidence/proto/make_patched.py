# Produces FileManager_spill.cpp from the original FileManager.cpp: exact replacements, each must apply once.
import sys
src, inc, dst = sys.argv[1], sys.argv[2], sys.argv[3]
text = open(src).read()
proto = open(inc).read()

def rep(old, new):
    global text
    n = text.count(old)
    assert n == 1, (n, old[:80])
    text = text.replace(old, new)

# 1. private access for the out-of-class prototype (layout unchanged); the real patch would use members instead
header_includes = [l for l in open(src.replace('FileManager.cpp', 'FileManager.h')).read().splitlines()
                   if l.startswith('#include') and 'FileManager.h' not in l]
rep('#include "td/telegram/files/FileManager.h"\n',
    '\n'.join(header_includes) + '\n#include <fcntl.h>\n#include <unistd.h>\n#include <cstdlib>\n#include <cstring>\n'
    '#include <map>\n#include <memory>\n#include <set>\n#include <atomic>\n'
    '#define private public\n#include "td/telegram/files/FileManager.h"\n#undef private\n')
# 2. prototype code after the verbosity definition
rep('int VERBOSITY_NAME(update_file) = VERBOSITY_NAME(INFO);\n',
    'int VERBOSITY_NAME(update_file) = VERBOSITY_NAME(INFO);\n\nvoid FileManager_spill_all(FileManager *fm);\n'
    'static FileNode *FileManager_restore(FileManager *fm, int32 node_id);\n'
    'static td_api::object_ptr<td_api::file> FileManager_spill_stats(FileManager *fm);\n')
rep('std::atomic<int64> FileManager::internal_load_id_;\n',
    'std::atomic<int64> FileManager::internal_load_id_;\n\n' + proto)
rep('FileNode *FileManager::get_file_node_raw(FileId file_id, FileNodeId *file_node_id);\n'
    if False else 'void FileManager::load_from_pmc(FileNodePtr node, bool new_remote, bool new_local, bool new_generate) {\n',
    '\n'
    'void FileManager::load_from_pmc(FileNodePtr node, bool new_remote, bool new_local, bool new_generate) {\n')
# 3. the single choke point: every FileNodePtr/FileView access ends here (FileManager.cpp:2682)
rep('''  if (file_node_id != nullptr) {
    *file_node_id = node_id;
  }
  return file_nodes_[node_id].get();
}''', '''  if (file_node_id != nullptr) {
    *file_node_id = node_id;
  }
  auto *node = file_nodes_[node_id].get();
  if (node == nullptr) {
    node = FileManager_restore(this, node_id);  // synchronous restore of a spilled node
  }
  return node;
}''')
# 4. test hooks: getFile(-777) spills every idle node, getFile(-778) returns statistics
rep('''td_api::object_ptr<td_api::file> FileManager::get_file_object(FileId file_id) {
''', '''td_api::object_ptr<td_api::file> FileManager::get_file_object(FileId file_id) {
  if (file_id.get() == -777) {
    FileManager_spill_all(this);  // called from a request handler, so no caller holds a FileNode pointer
    return FileManager_spill_stats(this);
  }
  if (file_id.get() == -778) {
    return FileManager_spill_stats(this);
  }
''')
open(dst, 'w').write(text)
print('ok')

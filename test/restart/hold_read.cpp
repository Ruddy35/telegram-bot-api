//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//

// Test-only library for test/restart/continuation_test.py, which is preloaded to the server with LD_PRELOAD: the thread
// of the main Sessions of TDLib, which has just read the answers of the fake DC from a connection, goes on only when the
// test allows it, as if the thread was preempted right after read(). So the test puts answers, which TDLib received
// before its network was disabled, between two steps of a hot handover, and the server isn't changed for the test.
//
// $RESTART_TEST_HOLD_READ is a directory. The next read, which returns data of the TCP connection with the local port
// written in the file "arm", is held: the file is renamed to "held", and read() returns when the file "go" appears.

#include <arpa/inet.h>
#include <dlfcn.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

using ReadFunction = ssize_t (*)(int, void *, size_t);

ReadFunction get_real_read() {
  static const auto result = reinterpret_cast<ReadFunction>(dlsym(RTLD_NEXT, "read"));
  return result;
}

int get_armed_port(const std::string &path) {
  int port = 0;
  auto *file = std::fopen(path.c_str(), "r");
  if (file != nullptr) {
    if (std::fscanf(file, "%d", &port) != 1) {
      port = 0;
    }
    std::fclose(file);
  }
  return port;
}

int get_local_port(int fd) {
  sockaddr_in address;
  socklen_t length = sizeof(address);
  if (getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length) != 0 || address.sin_family != AF_INET) {
    return -1;
  }
  return ntohs(address.sin_port);
}

}  // namespace

extern "C" ssize_t read(int fd, void *buffer, size_t size) {
  static const std::string directory = [] {
    const char *value = std::getenv("RESTART_TEST_HOLD_READ");
    return std::string(value == nullptr ? "" : value);
  }();
  auto result = get_real_read()(fd, buffer, size);
  auto saved_errno = errno;
  // reads of 8 bytes are those of eventfd
  if (result > 8 && !directory.empty()) {
    auto armed_path = directory + "/arm";
    if (access(armed_path.c_str(), F_OK) == 0 && get_local_port(fd) == get_armed_port(armed_path) &&
        std::rename(armed_path.c_str(), (directory + "/held").c_str()) == 0) {
      while (access((directory + "/go").c_str(), F_OK) != 0) {
        usleep(1000);
      }
    }
  }
  errno = saved_errno;
  return result;
}

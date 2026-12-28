//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//

// Test-only library for test/restart/world.py, which is preloaded with LD_PRELOAD, so that the server binary of a release
// runs unchanged under the conditions of production, which a test machine doesn't have. Each part is off without its
// environment variable:
//
// WORLD_RSA_PUBLIC_KEY  the public key of the fake Telegram server (PEM). TDLib reads the public keys, which it trusts, with
//                       OpenSSL 3 and gets this one instead of each of them, so that it creates temporary keys with the
//                       fake server, as a server with handover/0007-test-only-trust-test-rsa-key.patch does.
// WORLD_DISK_MS         the mean of an additional random time of fsync, fdatasync and, a quarter of it, rename: a cut of a hot
//                       handover takes 3.6-6 ms on a test machine and 22-61 ms in production.
// WORLD_NET_MS          the mean of an additional random time of a quarter of the reads from sockets, after the data was read,
//                       as if the thread was preempted there.
// WORLD_CLOCK           a file with the clock of the run (Clock below). The clocks of the process run with its speed, and the
//                       waits are as much shorter. world.py changes the speed during the run, so no wait is longer than 20
//                       milliseconds of the machine; a wait of an event loop then ends without an event, which every event
//                       loop expects. The watchdogs of the server, which expect a sign of life each 0.25 seconds of this clock,
//                       can't ask the main thread for its stack, because they would do it all the time.
// WORLD_CLOCK_WAITS=0   only the clocks run faster, the waits don't change, for a process, whose waits have no meaning.

#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

template <class FunctionT>
FunctionT get_real(const char *name) {
  return reinterpret_cast<FunctionT>(dlsym(RTLD_NEXT, name));
}

double get_number(const char *name) {
  const char *value = std::getenv(name);
  return value == nullptr ? 0.0 : std::atof(value);
}

// ---------------------------------------------------------------- the clock

struct Clock {
  std::atomic<std::uint64_t> version;  // odd, while it is being changed
  double start;                        // of the monotonic clock of the machine
  double shift;                        // of the clocks of the run at the start
  double speed;
};

const Clock *open_clock() {
  const char *path = std::getenv("WORLD_CLOCK");
  if (path == nullptr || *path == '\0') {
    return nullptr;
  }
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  void *data = fd < 0 ? MAP_FAILED : mmap(nullptr, sizeof(Clock), PROT_READ, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED) {
    std::fprintf(stderr, "world_preload: can't open %s\n", path);
    std::_Exit(3);
  }
  close(fd);
  return static_cast<const Clock *>(data);
}

const Clock *get_clock() {
  static const Clock *const result = open_clock();
  return result;
}

double get_machine_time(clockid_t clock) {
  timespec t{};
  syscall(SYS_clock_gettime, clock, &t);
  return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) * 1e-9;
}

// by how many seconds the clocks of the run are ahead of the clocks of the machine, and the speed of the clocks
double get_shift(const Clock &clock, double &speed) {
  while (true) {
    auto version = clock.version.load(std::memory_order_acquire);
    auto start = clock.start;
    auto shift = clock.shift;
    speed = clock.speed;
    std::atomic_thread_fence(std::memory_order_acquire);
    if (version % 2 == 0 && version == clock.version.load(std::memory_order_relaxed)) {
      return shift + (get_machine_time(CLOCK_MONOTONIC) - start) * (speed - 1);
    }
  }
}

timespec to_timespec(double seconds) {
  timespec result{};
  result.tv_sec = static_cast<time_t>(seconds);
  result.tv_nsec = static_cast<long>((seconds - static_cast<double>(result.tv_sec)) * 1e9);
  return result;
}

bool are_waits_changed() {
  static const bool result = [] {
    const char *value = std::getenv("WORLD_CLOCK_WAITS");
    return get_clock() != nullptr && (value == nullptr || std::strcmp(value, "0") != 0);
  }();
  return result;
}

constexpr double MAX_WAIT = 0.02;  // of the machine

// the wait of an event loop in milliseconds of the machine
int get_wait(int milliseconds) {
  if (milliseconds == 0 || !are_waits_changed()) {
    return milliseconds;
  }
  double speed = 1;
  get_shift(*get_clock(), speed);
  auto result = milliseconds < 0 ? MAX_WAIT * 1000 : std::ceil(milliseconds / speed);
  return static_cast<int>(std::fmin(result, MAX_WAIT * 1000));
}

void sleep_until(double run_time) {  // of the monotonic clock of the run
  while (true) {
    double speed = 1;
    auto left = run_time - get_machine_time(CLOCK_MONOTONIC) - get_shift(*get_clock(), speed);
    if (left <= 0) {
      return;
    }
    auto t = to_timespec(std::fmin(left / speed, MAX_WAIT) + 1e-6);
    syscall(SYS_nanosleep, &t, nullptr);
  }
}

void sleep_for(double seconds) {
  double speed = 1;
  auto shift = get_shift(*get_clock(), speed);
  sleep_until(get_machine_time(CLOCK_MONOTONIC) + shift + seconds);
}

// ---------------------------------------------------------------- the slow disk and the busy threads

void delay(double mean_ms) {
  static thread_local unsigned int seed = static_cast<unsigned int>(syscall(SYS_gettid)) * 2654435761u;
  auto random = static_cast<double>(rand_r(&seed)) / (static_cast<double>(RAND_MAX) + 1);
  auto t = to_timespec(-mean_ms * std::log(1 - random) / 1000);
  syscall(SYS_nanosleep, &t, nullptr);
}

void delay_disk(double share) {
  static const double mean_ms = get_number("WORLD_DISK_MS");
  if (mean_ms > 0) {
    delay(mean_ms * share);
  }
}

bool is_socket(int fd) {
  struct stat info;
  return fstat(fd, &info) == 0 && S_ISSOCK(info.st_mode);
}

void delay_read(int fd, ssize_t size) {
  static const double mean_ms = get_number("WORLD_NET_MS");
  static std::atomic<unsigned int> count{0};
  if (mean_ms > 0 && size > 0 && is_socket(fd) && count++ % 4 == 0) {
    auto saved_errno = errno;
    delay(mean_ms);
    errno = saved_errno;
  }
}

// ---------------------------------------------------------------- the trusted key

void *get_trusted_key() {
  static const char *const pem = std::getenv("WORLD_RSA_PUBLIC_KEY");
  if (pem == nullptr || *pem == '\0') {
    return nullptr;
  }
  auto create_bio = get_real<void *(*)(const void *, int)>("BIO_new_mem_buf");
  return create_bio(pem, static_cast<int>(std::strlen(pem)));
}

}  // namespace

extern "C" {

int clock_gettime(clockid_t clock, timespec *t) noexcept {
  auto result = static_cast<int>(syscall(SYS_clock_gettime, clock, t));
  if (result == 0 && get_clock() != nullptr &&
      (clock == CLOCK_REALTIME || clock == CLOCK_MONOTONIC || clock == CLOCK_MONOTONIC_RAW || clock == CLOCK_BOOTTIME ||
       clock == CLOCK_MONOTONIC_COARSE || clock == CLOCK_REALTIME_COARSE)) {
    double speed = 1;
    auto shift = get_shift(*get_clock(), speed);
    auto nanoseconds = static_cast<std::int64_t>(t->tv_nsec) + static_cast<std::int64_t>(shift * 1e9);
    t->tv_sec += static_cast<time_t>(nanoseconds / 1000000000);
    t->tv_nsec = static_cast<long>(nanoseconds % 1000000000);
  }
  return result;
}

time_t time(time_t *result) noexcept {
  timespec t{};
  clock_gettime(CLOCK_REALTIME, &t);
  if (result != nullptr) {
    *result = t.tv_sec;
  }
  return t.tv_sec;
}

int gettimeofday(timeval *result, void *) noexcept {
  timespec t{};
  clock_gettime(CLOCK_REALTIME, &t);
  result->tv_sec = t.tv_sec;
  result->tv_usec = t.tv_nsec / 1000;
  return 0;
}

int epoll_wait(int fd, epoll_event *events, int max_events, int timeout) {
  static const auto real = get_real<int (*)(int, epoll_event *, int, int)>("epoll_wait");
  return real(fd, events, max_events, get_wait(timeout));
}

int poll(pollfd *fds, nfds_t count, int timeout) {
  static const auto real = get_real<int (*)(pollfd *, nfds_t, int)>("poll");
  return real(fds, count, get_wait(timeout));
}

int nanosleep(const timespec *t, timespec *left) {
  if (!are_waits_changed()) {
    return static_cast<int>(syscall(SYS_nanosleep, t, left));
  }
  sleep_for(static_cast<double>(t->tv_sec) + static_cast<double>(t->tv_nsec) * 1e-9);
  return 0;
}

int clock_nanosleep(clockid_t clock, int flags, const timespec *t, timespec *left) {
  if (!are_waits_changed()) {
    return syscall(SYS_clock_nanosleep, clock, flags, t, left) == 0 ? 0 : errno;
  }
  auto seconds = static_cast<double>(t->tv_sec) + static_cast<double>(t->tv_nsec) * 1e-9;
  if ((flags & TIMER_ABSTIME) != 0) {
    timespec now{};
    clock_gettime(clock, &now);
    seconds -= static_cast<double>(now.tv_sec) + static_cast<double>(now.tv_nsec) * 1e-9;
  }
  sleep_for(seconds);
  return 0;
}

int usleep(useconds_t microseconds) {
  auto t = to_timespec(microseconds * 1e-6);
  return nanosleep(&t, nullptr);
}

int pthread_kill(pthread_t thread, int signal) noexcept {
  static const auto real = get_real<int (*)(pthread_t, int)>("pthread_kill");
  return get_clock() != nullptr && signal == SIGRTMIN + 2 ? 0 : real(thread, signal);
}

int fsync(int fd) {
  delay_disk(1);
  return static_cast<int>(syscall(SYS_fsync, fd));
}

int fdatasync(int fd) {
  delay_disk(1);
  return static_cast<int>(syscall(SYS_fdatasync, fd));
}

int rename(const char *from, const char *to) noexcept {
  static const auto real = get_real<int (*)(const char *, const char *)>("rename");
  delay_disk(0.25);
  return real(from, to);
}

ssize_t read(int fd, void *buffer, size_t size) {
  static const auto real = get_real<ssize_t (*)(int, void *, size_t)>("read");
  auto result = real(fd, buffer, size);
  delay_read(fd, result);
  return result;
}

void *PEM_read_bio_PUBKEY(void *bio, void **key, void *callback, void *argument) {
  static const auto real = get_real<void *(*)(void *, void **, void *, void *)>("PEM_read_bio_PUBKEY");
  auto trusted_key = get_trusted_key();
  return real(trusted_key == nullptr ? bio : trusted_key, key, callback, argument);
}

}  // extern "C"

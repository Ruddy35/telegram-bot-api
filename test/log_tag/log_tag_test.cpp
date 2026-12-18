//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Targeted test of td-patch 0009-shared-log-tag.patch, the log tags of TDLib instances (RESTARTS.md, "Log messages").
// The actors of a TDLib instance share one ActorContext, and so do the actors of the Client of the server; every
// scheduler thread reads the tag of the context of its running actor through the thread-local LOG_TAG while it writes a
// log line. Before the patch two places of TDLib changed the tag of such a shared context: get_handshake_semaphore of
// GenAuthKeyActor (net/Session.cpp) before the creation of every auth key, and Td::dec_stop_cnt (Td.cpp) at the close
// of the instance. The test runs their former sequences of calls and the sequences of the patch with the real
// ActorInfo::set_context and Actor::set_tag, and checks:
// - after each step, that the former sequence of get_handshake_semaphore empties the tag of the shared context and moves
//   a tag of 16 or more characters to a new buffer, so that the old one, which other threads read, is freed, and that
//   the former sequence of Td::dec_stop_cnt moves such a tag too, while the sequences of the patch never change the
//   context, and the semaphore actor of the patch gets an empty context;
// - while an actor on another scheduler, which shares the context, logs lines: with the former sequence some lines get a
//   wrong tag, as "[#\0087968824.2]" in test/restart/hot_handover_test.py (reported), with the patch none (checked);
// - that net/Session.cpp and Td.cpp of td/td/telegram have the sequences of the patch.
//
// Usage: log-tag-test <path to td/td/telegram>
//
#include "td/actor/actor.h"
#include "td/actor/ConcurrentScheduler.h"

#include "td/utils/common.h"
#include "td/utils/filesystem.h"
#include "td/utils/logging.h"
#include "td/utils/Slice.h"
#include "td/utils/Time.h"

#include <atomic>
#include <cstdio>
#include <memory>
#include <string>

namespace {

int failures = 0;

#define CHECK_TEST(condition, ...)            \
  do {                                        \
    if (!(condition)) {                       \
      std::printf("FAILED %s: ", #condition); \
      std::printf(__VA_ARGS__);               \
      std::printf(" at line %d\n", __LINE__); \
      failures++;                             \
    }                                         \
  } while (false)

const std::string SHORT_TAG = "1087968824.2";      // 12 characters: kept in the string object itself
const std::string LONG_TAG = "1087968824.123456";  // 17 characters: kept in a buffer on the heap

// the tag of a context: the pointer, which other threads read, and its text; a stale pointer is only compared
struct TagState {
  const char *pointer;
  std::string text;
};

TagState get_state(const td::ActorContext &context) {
  return {context.tag_, context.tag_ == nullptr ? std::string("<null>") : std::string(context.tag_)};
}

class Probe final : public td::Actor {
 public:
  void start_up() final {
  }
};

// get_handshake_semaphore of GenAuthKeyActor before td-patch 0009 without the creation of the semaphore
template <class F>
void old_semaphore_sequence(td::Actor &actor, F &&observe) {
  auto old_context = actor.set_context(std::make_shared<td::ActorContext>());
  observe("set_context(new)");
  auto old_tag = actor.set_tag(td::string());
  observe("set_tag(empty)");
  actor.set_context(std::move(old_context));
  observe("set_context(old)");
  actor.set_tag(std::move(old_tag));
  observe("set_tag(old)");
}

// get_handshake_semaphore of td-patch 0009; returns the context of the actor created in the empty context
template <class F>
std::shared_ptr<td::ActorContext> new_semaphore_sequence(F &&observe) {
  auto empty_context = std::make_shared<td::ActorContext>();
  empty_context->this_ptr_ = empty_context;
  auto *current_context = td::Scheduler::context();
  auto *current_tag = LOG_TAG;
  td::Scheduler::context() = empty_context.get();
  LOG_TAG = nullptr;
  auto probe = td::create_actor<Probe>("Semaphore");
  auto probe_context = probe.get().get_actor_unsafe()->get_context_weak_ptr().lock();
  observe("empty context");
  td::Scheduler::context() = current_context;
  LOG_TAG = current_tag;
  observe("restored");
  return probe_context;
}

class Main final : public td::Actor {
 public:
  explicit Main(std::shared_ptr<std::atomic<int>> phase) : phase_(std::move(phase)) {
  }

  void start_up() final {
    check_semaphore_sequences();
    check_stop_sequences();
    start_concurrent();
  }

  void on_finished() {
    if (++finished_count_ == 2) {
      td::Scheduler::instance()->finish();
      stop();
    }
  }

 private:
  std::shared_ptr<std::atomic<int>> phase_;
  int finished_count_ = 0;

  // a context of the instance with the tag, as Client::start_up of the server sets it
  std::shared_ptr<td::ActorContext> set_shared_context(const std::string &tag) {
    auto context = std::make_shared<td::ActorContext>();
    set_context(context);
    set_tag(tag);
    return context;
  }

  void check_semaphore_sequences() {
    for (const auto &tag : {SHORT_TAG, LONG_TAG}) {
      bool is_long = tag.size() >= 16;
      // the former sequence
      auto shared = set_shared_context(tag);
      auto before = get_state(*shared);
      bool was_emptied = false;
      old_semaphore_sequence(*this, [&](const char *step) {
        auto state = get_state(*shared);
        if (state.text.empty()) {
          was_emptied = true;
          std::printf("former get_handshake_semaphore, tag of %zu characters, after %s: the shared tag is empty\n",
                      tag.size(), step);
        }
      });
      auto after = get_state(*shared);
      CHECK_TEST(was_emptied, "the former sequence didn't empty the shared tag of %zu characters", tag.size());
      CHECK_TEST(after.text == tag, "the former sequence didn't restore the tag: %s", after.text.c_str());
      CHECK_TEST((after.pointer != before.pointer) == is_long,
                 "the former sequence %s the buffer of a tag of %zu characters",
                 after.pointer != before.pointer ? "moved" : "kept", tag.size());
      if (is_long) {
        std::printf(
            "former get_handshake_semaphore, tag of %zu characters: moved to a new buffer, the old one is "
            "freed while other threads may read it\n",
            tag.size());
      }

      // the sequence of the patch
      shared = set_shared_context(tag);
      before = get_state(*shared);
      bool is_changed = false;
      auto probe_context = new_semaphore_sequence([&](const char *step) {
        auto state = get_state(*shared);
        if (state.pointer != before.pointer || state.text != before.text) {
          is_changed = true;
          std::printf("get_handshake_semaphore of the patch changed the shared tag after %s\n", step);
        }
      });
      CHECK_TEST(!is_changed && get_state(*shared).pointer == before.pointer,
                 "the sequence of the patch changed the shared context");
      CHECK_TEST(td::Scheduler::context() == shared.get() && LOG_TAG == shared->tag_,
                 "the sequence of the patch didn't restore the context of the actor");
      CHECK_TEST(probe_context != nullptr && probe_context != shared && probe_context->tag_ == nullptr,
                 "the semaphore actor doesn't have an empty context");
    }
  }

  void check_stop_sequences() {
    for (const auto &tag : {SHORT_TAG, LONG_TAG}) {
      bool is_long = tag.size() >= 16;
      for (bool is_patched : {false, true}) {
        // Td::Td sets a new context, which gets a copy of the tag of the client's context
        auto client_context = set_shared_context(tag);
        auto before = get_state(*client_context);
        auto old_context = set_context(std::make_shared<td::ActorContext>());
        CHECK_TEST(old_context == client_context, "set_context returned another context");
        // Td::dec_stop_cnt sets the client's context again
        td::ActorContext empty_context;
        if (is_patched) {
          td::Scheduler::context() = &empty_context;
        }
        set_context(std::move(old_context));
        auto after = get_state(*client_context);
        CHECK_TEST(after.text == tag && td::Scheduler::context() == client_context.get(),
                   "the context of the client after the close: %s", after.text.c_str());
        if (is_patched) {
          CHECK_TEST(after.pointer == before.pointer, "Td::dec_stop_cnt of the patch moved the tag of %zu characters",
                     tag.size());
        } else {
          CHECK_TEST((after.pointer != before.pointer) == is_long,
                     "the former Td::dec_stop_cnt %s the buffer of a tag of %zu characters",
                     after.pointer != before.pointer ? "moved" : "kept", tag.size());
        }
      }
    }
  }

  // an actor on another scheduler logs lines with the shared tag, while the former sequence and then the sequence of
  // the patch run on a third one
  void start_concurrent();
};

// counts the lines of the probe with a wrong tag in each phase
class Sink final : public td::LogInterface {
 public:
  std::atomic<int> *phase = nullptr;
  std::atomic<td::int64> lines[3] = {};
  std::atomic<td::int64> wrong[3] = {};
  std::atomic<td::int64> torn[3] = {};  // with a byte 0 in the tag
  std::string first_torn;
  std::atomic<bool> has_first_torn{false};
  std::string first_wrong;
  std::atomic<bool> has_first_wrong{false};

 private:
  void do_append(int /*log_level*/, td::CSlice slice) final {
    std::string line = slice.str();
    if (line.find("tag probe") == std::string::npos) {
      return;
    }
    auto current_phase = phase->load();
    if (current_phase < 0 || current_phase > 2) {
      return;
    }
    lines[current_phase]++;
    auto begin = line.find("[#");
    auto end = begin == std::string::npos ? std::string::npos : line.find(']', begin);
    bool is_right = end != std::string::npos && line.substr(begin + 2, end - begin - 2) == SHORT_TAG;
    if (!is_right && end != std::string::npos && line.substr(begin, end - begin).find('\0') != std::string::npos) {
      torn[current_phase]++;
      bool expected = false;
      if (has_first_torn.compare_exchange_strong(expected, true)) {
        for (auto c : line.substr(begin, end - begin + 1)) {
          first_torn += c == '\0' ? std::string("\\0") : std::string(1, c);
        }
      }
    }
    if (!is_right) {
      wrong[current_phase]++;
      bool expected = false;
      if (has_first_wrong.compare_exchange_strong(expected, true)) {
        for (auto c : line.substr(0, 80)) {
          if (c == '\0') {
            first_wrong += "\\0";
          } else if (c == '\t') {
            first_wrong += "\\t";
          } else {
            first_wrong += c;
          }
        }
      }
    }
  }
};

Sink sink;

class Logger final : public td::Actor {
 public:
  Logger(std::shared_ptr<std::atomic<int>> phase, td::ActorId<Main> main) : phase_(std::move(phase)), main_(main) {
  }

  void start_up() final {
    auto deadline = td::Time::now() + 30.0;
    while (phase_->load() != 3 && td::Time::now() < deadline) {
      LOG(WARNING) << "tag probe";
    }
    send_closure(main_, &Main::on_finished);
    stop();
  }

 private:
  std::shared_ptr<std::atomic<int>> phase_;
  td::ActorId<Main> main_;
};

class Mutator final : public td::Actor {
 public:
  Mutator(std::shared_ptr<std::atomic<int>> phase, td::ActorId<Main> main) : phase_(std::move(phase)), main_(main) {
  }

  void start_up() final {
    // 0.3 seconds of the former sequence, then 0.3 seconds of the sequence of the patch
    auto end = td::Time::now() + 0.3;
    phase_->store(0);
    while (td::Time::now() < end) {
      old_semaphore_sequence(*this, [](const char *) {});
    }
    phase_->store(1);
    end = td::Time::now() + 0.3;
    while (td::Time::now() < end) {
      new_semaphore_sequence([](const char *) {});
    }
    phase_->store(2);
    end = td::Time::now() + 0.1;
    while (td::Time::now() < end) {
    }
    phase_->store(3);
    send_closure(main_, &Main::on_finished);
    stop();
  }

 private:
  std::shared_ptr<std::atomic<int>> phase_;
  td::ActorId<Main> main_;
};

void Main::start_concurrent() {
  set_shared_context(SHORT_TAG);
  // both actors share the context of their creator, as the actors of a TDLib instance share Global
  td::create_actor_on_scheduler<Logger>("Logger", 2, phase_, actor_id(this)).release();
  td::create_actor_on_scheduler<Mutator>("Mutator", 1, phase_, actor_id(this)).release();
}

std::string get_function(const std::string &source, const std::string &header, const std::string &end) {
  auto begin = source.find(header);
  if (begin == std::string::npos) {
    return std::string();
  }
  auto finish = source.find(end, begin);
  return finish == std::string::npos ? std::string() : source.substr(begin, finish - begin);
}

bool has_in_order(const std::string &text, std::initializer_list<const char *> parts) {
  std::size_t pos = 0;
  for (auto part : parts) {
    pos = text.find(part, pos);
    if (pos == std::string::npos) {
      return false;
    }
    pos++;
  }
  return !text.empty();
}

void check_sources(const std::string &dir) {
  auto read = [](const std::string &path) {
    auto r = td::read_file_str(path);
    CHECK_TEST(r.is_ok(), "can't read %s", path.c_str());
    return r.is_ok() ? r.move_as_ok() : std::string();
  };
  auto semaphore =
      get_function(read(dir + "/net/Session.cpp"), "Semaphore &get_handshake_semaphore() {", "return *semaphore_;");
  CHECK_TEST(has_in_order(semaphore,
                          {"if (semaphore_ == nullptr) {", "auto empty_context = std::make_shared<ActorContext>();",
                           "empty_context->this_ptr_ = empty_context;", "auto *current_context = Scheduler::context();",
                           "auto *current_tag = LOG_TAG;", "Scheduler::context() = empty_context.get();",
                           "LOG_TAG = nullptr;", "init_thread_local<Semaphore>(semaphore_, 50);",
                           "Scheduler::context() = current_context;", "LOG_TAG = current_tag;"}) &&
                 semaphore.find("set_context(") == std::string::npos && semaphore.find("set_tag(") == std::string::npos,
             "GenAuthKeyActor::get_handshake_semaphore in net/Session.cpp doesn't have the sequence of td-patch 0009");
  auto stop = get_function(read(dir + "/Td.cpp"), "void Td::dec_stop_cnt() {", "\n}\n");
  CHECK_TEST(has_in_order(stop, {"ActorContext empty_context;", "Scheduler::context() = &empty_context;",
                                 "set_context(std::move(old_context_));"}),
             "Td::dec_stop_cnt in Td.cpp doesn't have the sequence of td-patch 0009");
}

}  // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    std::printf("Usage: %s <path to td/td/telegram>\n", argv[0]);
    return 2;
  }
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  check_sources(argv[1]);

  SET_VERBOSITY_LEVEL(VERBOSITY_NAME(WARNING));
  auto phase = std::make_shared<std::atomic<int>>(-1);
  sink.phase = phase.get();
  auto *old_log_interface = td::log_interface;
  td::log_interface = &sink;
  {
    td::ConcurrentScheduler scheduler(2, 0);
    scheduler.create_actor_unsafe<Main>(0, "Main", phase).release();
    scheduler.start();
    while (scheduler.run_main(10)) {
    }
    scheduler.finish();
  }
  td::log_interface = old_log_interface;

  std::printf(
      "lines of an actor, which shares the context, on another thread: %lld while the former "
      "get_handshake_semaphore ran, %lld of them with a wrong tag; %lld while the one of the patch ran, %lld of "
      "them with a wrong tag\n",
      static_cast<long long>(sink.lines[0].load()), static_cast<long long>(sink.wrong[0].load()),
      static_cast<long long>(sink.lines[1].load()), static_cast<long long>(sink.wrong[1].load()));
  if (sink.has_first_wrong.load()) {
    std::printf("first line with a wrong tag: %s\n", sink.first_wrong.c_str());
  }
  std::printf(
      "lines with a byte 0 in the tag: %lld while the former sequence ran, %lld while the one of the patch "
      "ran%s%s\n",
      static_cast<long long>(sink.torn[0].load()), static_cast<long long>(sink.torn[1].load()),
      sink.has_first_torn.load() ? "; the first one: " : "", sink.first_torn.c_str());
  CHECK_TEST(
      sink.lines[1].load() > 0 && sink.wrong[1].load() == 0 && sink.wrong[2].load() == 0 && sink.torn[1].load() == 0,
      "lines with a wrong tag while the sequence of the patch ran");
  CHECK_TEST(sink.lines[0].load() > 0, "no lines while the former sequence ran");
  std::printf(failures == 0 ? "ALL CHECKS PASSED\n" : "%d CHECKS FAILED\n", failures);
  return failures == 0 ? 0 : 1;
}

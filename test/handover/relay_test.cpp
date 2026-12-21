//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Component test of the relay of pushes of a hot handover, td/td/telegram/net/UpdateRelay.h of td-patch 0008 (report
// RC2, 4.6 p. 1, 6.5 "Relay"): the journal before a subscription and the direct copies after it, the order of the
// producer, the filter of the own copies, two bots, the erase, the limit, the end of an instance, the counts of each
// instance for its line at its close (report 7.4), and publications at the same time as a subscription on real threads
// (P13), which the build under ThreadSanitizer checks for races. No
// check depends on time: the threads wait only for counts, which the other threads reach.
//
// Usage: relay-test
//
#include "td/telegram/net/UpdateRelay.h"

#include "td/utils/buffer.h"
#include "td/utils/common.h"
#include "td/utils/Slice.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

int failed_count = 0;
int passed_count = 0;

#define CHECK_TEST(condition, ...)                     \
  do {                                                 \
    if (condition) {                                   \
      passed_count++;                                  \
    } else {                                           \
      failed_count++;                                  \
      std::printf("FAILED %s:%d: ", __FILE__, __LINE__); \
      std::printf(__VA_ARGS__);                        \
      std::printf("\n");                               \
    }                                                  \
  } while (false)

td::BufferSlice make(const std::string &text) {
  return td::BufferSlice(td::Slice(text));
}

std::string text(const td::BufferSlice &slice) {
  return slice.as_slice().str();
}

// the copies, which a consumer got through its callback; the callback is called under the mutex of the relay, but the
// test reads them from another thread
struct Received {
  std::mutex mutex;
  std::vector<std::pair<std::string, td::uint64>> copies;

  td::UpdateRelay::Consumer callback() {
    return [this](td::BufferSlice &&update, td::uint64 auth_key_id) {
      std::lock_guard<std::mutex> guard(mutex);
      copies.emplace_back(text(update), auth_key_id);
    };
  }

  std::vector<std::string> texts() {
    std::lock_guard<std::mutex> guard(mutex);
    std::vector<std::string> result;
    for (auto &copy : copies) {
      result.push_back(copy.first);
    }
    return result;
  }
};

std::vector<std::string> texts(const td::vector<td::UpdateRelay::Copy> &copies) {
  std::vector<std::string> result;
  for (auto &copy : copies) {
    result.push_back(text(copy.update));
  }
  return result;
}

const int A = 1;  // the producers and consumers are opaque pointers, the Globals of the instances in TDLib
const int B = 2;
const int B2 = 3;

void test_journal_then_direct() {
  td::UpdateRelay relay(100);
  relay.add_producer(&A);
  relay.publish(&A, make("u1"), 11);
  relay.publish(&A, make("u2"), 12);
  Received received;
  auto taken = relay.subscribe(&B, received.callback());
  CHECK_TEST((texts(taken) == std::vector<std::string>{"u1", "u2"}), "the journal is taken in the order of publication");
  CHECK_TEST(taken.size() == 2 && taken[0].auth_key_id == 11 && taken[1].auth_key_id == 12, "the keys are kept");
  CHECK_TEST(received.texts().empty(), "the taken copies aren't sent again");
  relay.publish(&A, make("u3"), 13);
  relay.publish(&A, make("u4"), 14);
  CHECK_TEST((received.texts() == std::vector<std::string>{"u3", "u4"}), "later copies are sent at once, in order");
  auto stats = relay.get_stats();
  CHECK_TEST(stats.published == 4 && stats.sent == 2 && stats.taken == 2 && stats.size == 4 && stats.max_size == 4 &&
                 stats.dropped == 0 && stats.producers == 1 && stats.has_consumer,
             "statistics");
}

void test_own_copies_and_second_attempt() {
  // K2: the next instance copies its own pushes too; it doesn't get them back, but its second attempt gets everything
  td::UpdateRelay relay(100);
  relay.add_producer(&A);
  relay.add_producer(&B);
  relay.publish(&A, make("a1"), 1);
  relay.publish(&B, make("b0"), 7);  // a push of the next instance before its subscription
  Received first;
  auto taken = relay.subscribe(&B, first.callback());
  CHECK_TEST((texts(taken) == std::vector<std::string>{"a1"}),
             "the first attempt takes the copies of the old instance, not its own");
  relay.publish(&B, make("b1"), 2);
  relay.publish(&A, make("a2"), 3);
  relay.publish(&B, make("b2"), 4);
  CHECK_TEST((first.texts() == std::vector<std::string>{"a2"}), "an instance never gets its own copies");
  // the first attempt fails: its instance is removed, the old instance still publishes, so the journal is kept
  CHECK_TEST(!relay.remove_instance(&B), "the journal is kept for the second attempt");
  relay.publish(&A, make("a3"), 5);
  Received second;
  taken = relay.subscribe(&B2, second.callback());
  CHECK_TEST((texts(taken) == std::vector<std::string>{"a1", "b0", "b1", "a2", "b2", "a3"}),
             "the second attempt takes the copies of both instances in the order of publication");
  relay.publish(&A, make("a4"), 6);
  CHECK_TEST((second.texts() == std::vector<std::string>{"a4"}), "and then gets the later copies");
  CHECK_TEST(first.texts().size() == 1, "the failed attempt gets nothing more");
}

void test_end_of_instances() {
  {
    // the old instance is closed before the next one subscribed: nothing has read the journal, so it is kept
    td::UpdateRelay relay(100);
    relay.add_producer(&A);
    relay.publish(&A, make("a1"), 1);
    CHECK_TEST(!relay.remove_instance(&A), "the journal of an unread relay is kept");
    Received received;
    auto taken = relay.subscribe(&B, received.callback());
    CHECK_TEST((texts(taken) == std::vector<std::string>{"a1"}), "the late next instance gets the copies");
  }
  {
    // the old instance is closed, then the consumer: nothing can need the journal anymore
    td::UpdateRelay relay(100);
    relay.add_producer(&A);
    relay.publish(&A, make("a1"), 1);
    Received received;
    relay.subscribe(&B, received.callback());
    CHECK_TEST(!relay.remove_instance(&A), "the consumer is still there");
    CHECK_TEST(relay.remove_instance(&B), "the journal is erased, when no producer and no consumer is left");
    CHECK_TEST(relay.get_stats().size == 0, "erased");
  }
  {
    // the next instance became normal: an explicit erase; a cancel of the old instance is the same
    td::UpdateRelay relay(100);
    relay.add_producer(&A);
    relay.publish(&A, make("a1"), 1);
    Received received;
    relay.subscribe(&B, received.callback());
    relay.unsubscribe(&B);
    relay.publish(&A, make("a2"), 2);
    CHECK_TEST(received.texts().empty(), "an unsubscribed consumer gets nothing");
    relay.remove_producer(&A);
    relay.erase();
    auto stats = relay.get_stats();
    CHECK_TEST(stats.size == 0 && stats.published == 0 && stats.producers == 0 && !stats.has_consumer, "erased");
    Received later;
    CHECK_TEST(relay.subscribe(&B2, later.callback()).empty(), "nothing is left after the erase");
  }
}

void test_producer_stats() {
  // report 7.4: the counts of each instance for its line at its close; the copies, which its Sessions publish after its
  // close started, are counted separately
  td::UpdateRelay relay(100);
  relay.add_producer(&A);
  relay.add_producer(&B);
  relay.publish(&A, make("a1"), 1);
  relay.publish(&B, make("b1"), 2);
  relay.publish(&A, make("a2"), 3);
  relay.mark_closing(&A);
  relay.publish(&A, make("a3"), 4);
  auto a = relay.get_producer_stats(&A);
  auto b = relay.get_producer_stats(&B);
  CHECK_TEST(a.published == 3 && a.published_closing == 1, "the copies of A and those after its close started: %d %d",
             static_cast<int>(a.published), static_cast<int>(a.published_closing));
  CHECK_TEST(b.published == 1 && b.published_closing == 0, "the copies of B");
  CHECK_TEST(relay.get_producer_stats(&B2).published == 0, "an instance, which published nothing");
  CHECK_TEST(!relay.remove_instance(&A), "B still publishes");
  relay.publish(&B, make("b2"), 5);
  CHECK_TEST(relay.get_producer_stats(&B).published == 2, "the counts of the others are kept after a close");
  relay.erase();
  CHECK_TEST(relay.get_producer_stats(&B).published == 0 && relay.get_producer_stats(&A).published == 0,
             "an erase resets the counts");
  // the closing mark ends with the instance: a later instance at the same address counts from the start
  relay.add_producer(&A);
  relay.publish(&A, make("a4"), 6);
  CHECK_TEST(relay.get_producer_stats(&A).published_closing == 0, "a new instance isn't closing");
}

void test_limit() {
  td::UpdateRelay relay(3);
  relay.add_producer(&A);
  Received received;
  for (int i = 1; i <= 5; i++) {
    relay.publish(&A, make("u" + std::to_string(i)), static_cast<td::uint64>(i));
  }
  auto stats = relay.get_stats();
  CHECK_TEST(stats.size == 3 && stats.dropped == 2 && stats.published == 5, "the journal keeps at most its limit");
  auto taken = relay.subscribe(&B, received.callback());
  CHECK_TEST((texts(taken) == std::vector<std::string>{"u1", "u2", "u3"}), "the first copies are kept");
  relay.publish(&A, make("u6"), 6);
  CHECK_TEST((received.texts() == std::vector<std::string>{"u6"}), "a full journal still sends copies at once");
  CHECK_TEST(relay.get_stats().dropped == 3, "and counts them as not kept");
}

void test_two_bots_and_producer_index() {
  auto *relay1 = td::UpdateRelays::get(1001);
  auto *relay2 = td::UpdateRelays::get(1002);
  CHECK_TEST(relay1 != relay2 && relay1 == td::UpdateRelays::get(1001), "one relay per bot");
  CHECK_TEST(td::UpdateRelays::get_producer_relay(&A) == nullptr, "no instance publishes at first");
  td::UpdateRelays::set_producer_relay(&A, relay1);
  td::UpdateRelays::set_producer_relay(&B, relay2);
  CHECK_TEST(td::UpdateRelays::get_producer_relay(&A) == relay1 && td::UpdateRelays::get_producer_relay(&B) == relay2,
             "each instance publishes to the relay of its bot");
  Received received1;
  Received received2;
  relay1->subscribe(&B2, received1.callback());
  relay2->subscribe(&B2, received2.callback());
  td::UpdateRelays::get_producer_relay(&A)->publish(&A, make("bot1"), 1);
  td::UpdateRelays::get_producer_relay(&B)->publish(&B, make("bot2"), 2);
  CHECK_TEST((received1.texts() == std::vector<std::string>{"bot1"}) &&
                 (received2.texts() == std::vector<std::string>{"bot2"}),
             "the relays of two bots are isolated");
  td::UpdateRelays::set_producer_relay(&A, nullptr);
  td::UpdateRelays::set_producer_relay(&B, nullptr);
  CHECK_TEST(td::UpdateRelays::get_producer_relay(&A) == nullptr && td::UpdateRelays::get_producer_relay(&B) == nullptr,
             "the instances publish no more");
  relay1->erase();
  relay2->erase();
}

// the index of the producers is changed by the instances, while the Sessions of all bots read it on other threads
void test_producer_index_threads() {
  auto *relay = td::UpdateRelays::get(1003);
  int producer = 0;
  int other = 0;
  std::atomic<bool> is_done{false};
  std::atomic<int> found{0};
  std::thread writer([&] {
    for (int i = 0; i < 2000; i++) {
      td::UpdateRelays::set_producer_relay(&producer, i % 2 == 0 ? relay : nullptr);
    }
    td::UpdateRelays::set_producer_relay(&other, relay);
    is_done.store(true, std::memory_order_release);
  });
  std::thread reader([&] {
    while (!is_done.load(std::memory_order_acquire)) {
      if (td::UpdateRelays::get_producer_relay(&producer) == relay) {
        found.fetch_add(1, std::memory_order_relaxed);
      }
    }
  });
  writer.join();
  reader.join();
  CHECK_TEST(td::UpdateRelays::get_producer_relay(&producer) == nullptr &&
                 td::UpdateRelays::get_producer_relay(&other) == relay,
             "the last value of each instance is read");
  td::UpdateRelays::set_producer_relay(&other, nullptr);
}

// P13: producers on real threads publish, while the consumer subscribes; every copy reaches the consumer exactly once,
// either taken from the journal or sent at once, and the copies of each producer in the order of their publication
void test_threads(int round) {
  const int PRODUCERS = 3;
  const int COPIES = 300;
  td::UpdateRelay relay(PRODUCERS * COPIES);
  int producers[PRODUCERS];
  for (auto &producer : producers) {
    relay.add_producer(&producer);
  }
  std::atomic<int> published{0};
  // the consumer subscribes after this many publications, which the producers reach: a different point every round
  const int subscribe_after = round * 7 % (PRODUCERS * COPIES);
  Received received;
  td::vector<td::UpdateRelay::Copy> taken;
  std::vector<std::thread> threads;
  for (int p = 0; p < PRODUCERS; p++) {
    threads.emplace_back([&, p] {
      for (int i = 0; i < COPIES; i++) {
        relay.publish(&producers[p], make(std::to_string(p) + ":" + std::to_string(i)), static_cast<td::uint64>(p));
        published.fetch_add(1, std::memory_order_release);
      }
    });
  }
  threads.emplace_back([&] {
    while (published.load(std::memory_order_acquire) < subscribe_after) {
      std::this_thread::yield();
    }
    taken = relay.subscribe(&B, received.callback());
  });
  for (auto &thread : threads) {
    thread.join();
  }
  std::vector<std::string> all = texts(taken);
  auto direct = received.texts();
  all.insert(all.end(), direct.begin(), direct.end());
  bool is_ok = static_cast<int>(all.size()) == PRODUCERS * COPIES;
  std::vector<int> next(PRODUCERS, 0);
  for (auto &copy : all) {
    auto colon = copy.find(':');
    int p = std::atoi(copy.substr(0, colon).c_str());
    int i = std::atoi(copy.substr(colon + 1).c_str());
    if (p < 0 || p >= PRODUCERS || i != next[p]) {
      is_ok = false;
      break;
    }
    next[p]++;
  }
  CHECK_TEST(is_ok, "round %d: %d copies, %d taken, %d sent at once: each exactly once and in the order of its producer",
             round, static_cast<int>(all.size()), static_cast<int>(taken.size()), static_cast<int>(direct.size()));
}

}  // namespace

int main() {
  test_journal_then_direct();
  test_own_copies_and_second_attempt();
  test_end_of_instances();
  test_limit();
  test_producer_stats();
  test_two_bots_and_producer_index();
  test_producer_index_threads();
  for (int round = 0; round < 100; round++) {
    test_threads(round);
  }
  std::printf("relay-test: %d passed, %d failed\n", passed_count, failed_count);
  if (failed_count != 0) {
    std::printf("SOME CHECKS FAILED\n");
    return 1;
  }
  std::printf("ALL CHECKS PASSED\n");
  return 0;
}

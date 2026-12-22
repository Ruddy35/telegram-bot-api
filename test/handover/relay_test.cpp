//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Component test of the relay of pushes of a hot handover, td/td/telegram/net/UpdateRelay.h of td-patch 0008 (report
// RC2, 4.6 p. 1, 6.5 "Relay"): the journal before a subscription and the direct copies after it, the order of the
// producer, the filter of the own copies, two bots, the erase, the limits of copies and bytes, the exact copies, the
// broken journal (4.8 row 8), the end of an instance, the counts of each
// instance for its line at its close (report 7.4), the end of the journal at the authorization of the next instance,
// the takeover by the old instance after two failures of the next one, the journal kept for a second attempt, which
// comes after the close of the old instance (4.8 rows 5-8), the index of the producers of each thread, and publications
// at the same time as a subscription on real threads (P13), which the build under ThreadSanitizer checks for races. No
// check depends on time: the threads wait only for counts, which the other threads reach.
//
// And of the seqs, which updates.getDifference passed without their containers, td/td/telegram/PassedSeqRanges.h of
// td-patch 0008 (I6): the ranges behave as a set of every single seq, and when there are too many of them, no seq,
// which was never received, is forgotten.
//
// And of the table of the sessions, which closed instances handed over, td/td/telegram/net/HandedOverSessions.h of
// td-patch 0008: it behaves as a table, whose every operation scans all records (the code before the review of round 3,
// C1), and an operation of a bot among 100000 records of others uses only its own records: the test counts the
// comparisons of the keys of the bots and the reads of the expirations.
//
// Usage: relay-test
//
#include "td/telegram/PassedSeqRanges.h"

#include "td/telegram/net/HandedOverSessions.h"
#include "td/telegram/net/UpdateRelay.h"

#include "td/utils/buffer.h"
#include "td/utils/common.h"
#include "td/utils/Slice.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <random>
#include <set>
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

// a bound of the bytes of a journal, which no test reaches, except test_journal_bytes
const size_t BIG = static_cast<size_t>(1) << 20;

// the identifiers of the instances in the relays (UpdateRelays::new_instance_id in TDLib)
const td::uint64 A = 1;
const td::uint64 B = 2;
const td::uint64 B2 = 3;
const td::uint64 B3 = 4;

void test_journal_then_direct() {
  td::UpdateRelay relay(100, BIG);
  relay.add_producer(A);
  relay.publish(A, make("u1"), 11);
  relay.publish(A, make("u2"), 12);
  Received received;
  auto taken = relay.subscribe(B, received.callback());
  CHECK_TEST((texts(taken) == std::vector<std::string>{"u1", "u2"}), "the journal is taken in the order of publication");
  CHECK_TEST(taken.size() == 2 && taken[0].auth_key_id == 11 && taken[1].auth_key_id == 12, "the keys are kept");
  CHECK_TEST(received.texts().empty(), "the taken copies aren't sent again");
  relay.publish(A, make("u3"), 13);
  relay.publish(A, make("u4"), 14);
  CHECK_TEST((received.texts() == std::vector<std::string>{"u3", "u4"}), "later copies are sent at once, in order");
  auto stats = relay.get_stats();
  CHECK_TEST(stats.published == 4 && stats.sent == 2 && stats.taken == 2 && stats.size == 4 && stats.max_size == 4 &&
                 stats.dropped == 0 && stats.producers == 1 && stats.has_consumer,
             "statistics");
}

void test_own_copies_and_second_attempt() {
  // K2: the next instance copies its own pushes too; it doesn't get them back, but its second attempt gets everything
  td::UpdateRelay relay(100, BIG);
  relay.add_producer(A);
  relay.add_producer(B);
  relay.publish(A, make("a1"), 1);
  relay.publish(B, make("b0"), 7);  // a push of the next instance before its subscription
  Received first;
  auto taken = relay.subscribe(B, first.callback());
  CHECK_TEST((texts(taken) == std::vector<std::string>{"a1"}),
             "the first attempt takes the copies of the old instance, not its own");
  relay.publish(B, make("b1"), 2);
  relay.publish(A, make("a2"), 3);
  relay.publish(B, make("b2"), 4);
  CHECK_TEST((first.texts() == std::vector<std::string>{"a2"}), "an instance never gets its own copies");
  // the first attempt fails: its instance is removed, the old instance still publishes, so the journal is kept
  CHECK_TEST(!relay.remove_instance(B), "the journal is kept for the second attempt");
  relay.publish(A, make("a3"), 5);
  Received second;
  taken = relay.subscribe(B2, second.callback());
  CHECK_TEST((texts(taken) == std::vector<std::string>{"a1", "b0", "b1", "a2", "b2", "a3"}),
             "the second attempt takes the copies of both instances in the order of publication");
  relay.publish(A, make("a4"), 6);
  CHECK_TEST((second.texts() == std::vector<std::string>{"a4"}), "and then gets the later copies");
  CHECK_TEST(first.texts().size() == 1, "the failed attempt gets nothing more");
}

void test_end_of_instances() {
  {
    // the old instance is closed before the next one subscribed: nothing has read the journal, so it is kept
    td::UpdateRelay relay(100, BIG);
    relay.add_producer(A);
    relay.publish(A, make("a1"), 1);
    CHECK_TEST(!relay.remove_instance(A), "the journal of an unread relay is kept");
    Received received;
    auto taken = relay.subscribe(B, received.callback());
    CHECK_TEST((texts(taken) == std::vector<std::string>{"a1"}), "the late next instance gets the copies");
  }
  {
    // the old instance is closed, then the consumer, after which the server creates no other next instance: nothing
    // can need the journal anymore
    td::UpdateRelay relay(100, BIG);
    relay.add_producer(A);
    relay.publish(A, make("a1"), 1);
    Received received;
    relay.subscribe(B, received.callback());
    relay.mark_last_attempt(B);
    CHECK_TEST(!relay.remove_instance(A), "the consumer is still there");
    CHECK_TEST(relay.remove_instance(B), "the journal is erased, when no producer and no consumer is left");
    CHECK_TEST(relay.get_stats().size == 0, "erased");
  }
  {
    // the authorized next instance is closed after the old one: its journal was stopped, no second attempt can come
    td::UpdateRelay relay(100, BIG);
    relay.add_producer(A);
    relay.add_producer(B);
    Received received;
    relay.subscribe(B, received.callback());
    relay.stop_journal(B);
    CHECK_TEST(!relay.remove_instance(A), "the consumer is still there");
    CHECK_TEST(relay.remove_instance(B), "the relay is erased after the authorized next instance");
  }
  {
    // the next instance became normal: an explicit erase; a cancel of the old instance is the same
    td::UpdateRelay relay(100, BIG);
    relay.add_producer(A);
    relay.publish(A, make("a1"), 1);
    Received received;
    relay.subscribe(B, received.callback());
    relay.unsubscribe(B);
    relay.publish(A, make("a2"), 2);
    CHECK_TEST(received.texts().empty(), "an unsubscribed consumer gets nothing");
    relay.remove_producer(A);
    relay.erase();
    auto stats = relay.get_stats();
    CHECK_TEST(stats.size == 0 && stats.published == 0 && stats.producers == 0 && !stats.has_consumer, "erased");
    Received later;
    CHECK_TEST(relay.subscribe(B2, later.callback()).empty(), "nothing is left after the erase");
  }
}

// report RC2, 4.8 row 6: the next instance failed after its subscription, and the old instance was closed before the
// second attempt subscribed; the journal is kept for it, because the consumer left by a failure, while the old instance
// still published
void test_second_attempt_after_close() {
  td::UpdateRelay relay(100, BIG);
  relay.add_producer(A);
  relay.add_producer(B);
  relay.publish(A, make("a1"), 1);
  Received first;
  relay.subscribe(B, first.callback());
  relay.publish(B, make("b1"), 2);
  relay.publish(A, make("a2"), 3);
  CHECK_TEST(!relay.remove_instance(B), "the failed next instance leaves the journal");
  CHECK_TEST(!relay.remove_instance(A), "the journal is kept after the close of the old instance");
  CHECK_TEST(relay.get_stats().size == 3, "with all copies");
  Received second;
  relay.add_producer(B2);
  auto taken = relay.subscribe(B2, second.callback());
  CHECK_TEST((texts(taken) == std::vector<std::string>{"a1", "b1", "a2"}),
             "the second attempt takes the copies of both instances after the close of the old one");
  relay.mark_last_attempt(B2);
  CHECK_TEST(relay.remove_instance(B2), "no producer is left, and the consumer, which left, has no second attempt");
  CHECK_TEST(relay.get_stats().size == 0, "erased");
}

// review finding E2: the old instance is closed, and the next instance fails before the server handled the close of
// the old one, so the server creates a second attempt; the journal is kept, until the server says that the failed
// next instance has none
void test_second_attempt_after_failure_after_close() {
  td::UpdateRelay relay(100, BIG);
  relay.add_producer(A);
  relay.add_producer(B);
  relay.publish(A, make("a1"), 1);
  Received first;
  relay.subscribe(B, first.callback());
  relay.publish(B, make("b1"), 2);
  relay.publish(A, make("a2"), 3);
  CHECK_TEST(!relay.remove_instance(A), "the old instance is closed first");
  CHECK_TEST(!relay.remove_instance(B), "the journal is kept after the failure of the next instance without producers");
  CHECK_TEST(relay.get_stats().size == 3, "with all copies: %zu", relay.get_stats().size);
  Received second;
  relay.add_producer(B2);
  relay.mark_last_attempt(B2);
  auto taken = relay.subscribe(B2, second.callback());
  CHECK_TEST((texts(taken) == std::vector<std::string>{"a1", "b1", "a2"}),
             "the second attempt takes the copies of the old instance and of the failed next instance");
  relay.publish(B2, make("b2"), 4);
  CHECK_TEST(relay.remove_instance(B2), "the last attempt failed too: the journal is erased");
  CHECK_TEST(relay.get_stats().size == 0, "erased");
  // the server said, that the next instance is the last attempt, before it failed (the old instance was closed)
  td::UpdateRelay late(100, BIG);
  late.add_producer(A);
  late.add_producer(B);
  late.publish(A, make("a1"), 1);
  Received consumer;
  late.subscribe(B, consumer.callback());
  CHECK_TEST(!late.remove_instance(A), "the consumer is there");
  CHECK_TEST(late.mark_last_attempt(B) && !late.mark_last_attempt(B), "an instance is marked once");
  CHECK_TEST(late.remove_instance(B), "the last attempt left: the journal is erased");
  // the last attempt fails, while the old instance still publishes: the old one takes it over or erases it at its close
  td::UpdateRelay alive(100, BIG);
  alive.add_producer(A);
  alive.add_producer(B2);
  alive.mark_last_attempt(B2);
  Received last;
  alive.subscribe(B2, last.callback());
  alive.publish(A, make("a1"), 1);
  CHECK_TEST(!alive.remove_instance(B2) && alive.get_stats().size == 1, "the old instance still publishes");
  CHECK_TEST(alive.remove_instance(A), "no second attempt can subscribe: the journal is erased at the close of A");
  // a mark is forgotten with the erased journal: it never applies to the instances of a later handover
  td::UpdateRelay next(100, BIG);
  next.add_producer(A);
  next.mark_last_attempt(B);
  next.erase();
  next.add_producer(A);
  next.publish(A, make("a1"), 1);
  Received again;
  next.subscribe(B, again.callback());
  CHECK_TEST(!next.remove_instance(B) && !next.remove_instance(A) && next.get_stats().size == 1,
             "the mark of an earlier handover is erased");
}

// report RC2, 4.8 rows 5 and 6 end at the authorization of the next instance: no second attempt can come, so its own
// copies and the journal aren't needed anymore; the consumer still gets every copy of the old instance at once
void test_journal_stopped() {
  td::UpdateRelay relay(100, BIG);
  relay.add_producer(A);
  relay.add_producer(B);
  relay.publish(A, make("a1"), 1);
  Received received;
  auto taken = relay.subscribe(B, received.callback());
  relay.publish(B, make("b1"), 2);
  CHECK_TEST(texts(taken).size() == 1 && relay.get_stats().size == 2, "before the authorization");
  relay.stop_journal(B);
  auto stats = relay.get_stats();
  CHECK_TEST(stats.size == 0 && stats.is_journal_stopped && stats.producers == 1 && stats.has_consumer,
             "the journal is erased and stopped, the next instance publishes no more and still consumes");
  relay.publish(A, make("a2"), 3);
  CHECK_TEST((received.texts() == std::vector<std::string>{"a2"}) && relay.get_stats().size == 0,
             "a later copy is sent at once and not kept");
  CHECK_TEST(relay.has_other_instances(B) && relay.has_other_instances(A), "each instance sees the other one");
  relay.erase();
  CHECK_TEST(!relay.get_stats().is_journal_stopped, "an erase starts the journal again for the next handover");
  relay.publish(A, make("a3"), 4);
  CHECK_TEST(relay.get_stats().size == 1, "kept again");
}

// report RC2, 4.8 row 7: the next instance failed twice; the old instance takes the copies, which the failed attempts
// published, and no instance handled, and stops publishing; the journal is erased
void test_take_over() {
  td::UpdateRelay relay(100, BIG);
  relay.add_producer(A);
  relay.add_producer(B);
  relay.publish(A, make("a1"), 1);
  Received first;
  relay.subscribe(B, first.callback());
  relay.publish(B, make("b1"), 2);
  CHECK_TEST(!relay.remove_instance(B), "the first failure");
  relay.add_producer(B2);
  Received second;
  relay.subscribe(B2, second.callback());
  relay.publish(B2, make("c1"), 3);
  relay.publish(A, make("a2"), 4);
  CHECK_TEST(!relay.remove_instance(B2), "the second failure");
  auto taken = relay.take_over(A);
  CHECK_TEST((texts(taken) == std::vector<std::string>{"b1", "c1"}),
             "the old instance takes the copies of both failed attempts in their order, not its own");
  auto stats = relay.get_stats();
  CHECK_TEST(stats.size == 0 && stats.producers == 0 && !stats.has_consumer && stats.is_journal_stopped,
             "the journal is erased, and nobody publishes or consumes");
  relay.publish(A, make("a3"), 5);  // a late push of a Session of the old instance
  CHECK_TEST(relay.get_stats().size == 0 && second.texts().size() == 1, "nothing is kept or sent after the takeover");
  CHECK_TEST(relay.remove_instance(A), "the close of the old instance ends the relay");
}

// report RC2, 4.8 row 8: a full journal is a failure, which the release of #0 reports before the commit
void test_journal_full() {
  td::UpdateRelay relay(2, BIG);
  relay.add_producer(A);
  relay.publish(A, make("u1"), 1);
  relay.publish(A, make("u2"), 2);
  CHECK_TEST(!relay.is_journal_full(), "a journal at its limit keeps every copy");
  relay.publish(A, make("u3"), 3);
  CHECK_TEST(relay.is_journal_full() && relay.get_stats().dropped == 1, "a copy, which isn't kept, is reported");
  relay.erase();
  CHECK_TEST(!relay.is_journal_full(), "an erase ends the failure");
}

// the bytes of the journal are bounded too, and the journal keeps exact copies, which don't keep the network buffer of
// a push alive (review findings E6, T3)
void test_journal_bytes() {
  td::UpdateRelay relay(100, 10);
  relay.add_producer(A);
  auto packet = make("0123456789abcdef");
  // a push, which a Session parses, is a part of the buffer of its packet
  auto push = packet.from_slice(packet.as_slice().substr(0, 4));
  relay.publish(A, push, 1);
  packet.as_mutable_slice()[0] = 'X';
  relay.publish(A, make("abcd"), 2);
  CHECK_TEST(relay.get_stats().bytes == 8 && !relay.is_journal_full(), "a journal below its bound in bytes: %d",
             static_cast<int>(relay.get_stats().bytes));
  relay.publish(A, make("abc"), 3);
  CHECK_TEST(relay.is_journal_full() && relay.get_stats().dropped == 1 && relay.get_stats().size == 2,
             "a copy above the bound in bytes isn't kept");
  relay.publish(A, make("ab"), 4);
  CHECK_TEST(relay.get_stats().bytes == 10 && relay.get_stats().size == 3, "a copy within the bound in bytes is kept");
  auto copies = relay.subscribe(B, nullptr);
  CHECK_TEST(texts(copies) == std::vector<std::string>({"0123", "abcd", "ab"}),
             "the journal keeps exact copies, which a later change of the buffer of the packet doesn't change: %s",
             copies.empty() ? "" : text(copies[0].update).c_str());
  relay.stop_journal(B);
  CHECK_TEST(relay.get_stats().bytes == 0, "the stop of the journal frees its bytes");
  relay.unsubscribe(B);
  relay.erase();
  relay.add_producer(A);
  relay.publish(A, make("0123"), 5);
  relay.erase();
  relay.add_producer(A);
  relay.publish(A, make("0123456789"), 6);
  CHECK_TEST(relay.get_stats().bytes == 10 && !relay.is_journal_full(), "an erase frees the bytes of the journal");
}

// after the commit a journal, which didn't keep a copy, is broken until the next instance is authorized or the old
// one takes it over: the old instance isn't closed meanwhile (report RC2, 4.8 row 8)
void test_journal_broken() {
  for (int end = 0; end < 3; end++) {
    td::UpdateRelay relay(1, BIG);
    relay.add_producer(A);
    relay.publish(A, make("u1"), 1);
    CHECK_TEST(!relay.is_journal_broken(), "a journal at its limit isn't broken");
    relay.publish(A, make("u2"), 2);
    CHECK_TEST(relay.is_journal_broken(), "a journal, which didn't keep a copy, is broken");
    relay.subscribe(B, nullptr);
    CHECK_TEST(relay.is_journal_broken(), "a subscription of the next instance doesn't end it: a second attempt can come");
    if (end == 0) {
      relay.stop_journal(B);
      CHECK_TEST(!relay.is_journal_broken() && relay.is_journal_full(), "the authorization of the next instance ends it");
    } else if (end == 1) {
      relay.take_over(A);
      CHECK_TEST(!relay.is_journal_broken(), "the takeover by the old instance ends it");
    } else {
      relay.erase();
      CHECK_TEST(!relay.is_journal_broken(), "an erase ends it");
    }
  }
}

// a new handover erases the journal of an earlier one, but not one, which another instance of the bot still uses
void test_other_instances() {
  td::UpdateRelay relay(100, BIG);
  CHECK_TEST(!relay.has_other_instances(A), "an empty relay");
  relay.add_producer(A);
  CHECK_TEST(!relay.has_other_instances(A) && relay.has_other_instances(B), "only the instance itself publishes");
  Received received;
  relay.subscribe(B3, received.callback());
  CHECK_TEST(relay.has_other_instances(A), "a consumer");
  relay.unsubscribe(B3);
  relay.add_producer(B);
  CHECK_TEST(relay.has_other_instances(A) && relay.has_other_instances(B), "another producer");
}

void test_producer_stats() {
  // report 7.4: the counts of each instance for its line at its close; the copies, which its Sessions publish after its
  // close started, are counted separately
  td::UpdateRelay relay(100, BIG);
  relay.add_producer(A);
  relay.add_producer(B);
  relay.publish(A, make("a1"), 1);
  relay.publish(B, make("b1"), 2);
  relay.publish(A, make("a2"), 3);
  relay.mark_closing(A);
  relay.publish(A, make("a3"), 4);
  auto a = relay.get_producer_stats(A);
  auto b = relay.get_producer_stats(B);
  CHECK_TEST(a.published == 3 && a.published_closing == 1, "the copies of A and those after its close started: %d %d",
             static_cast<int>(a.published), static_cast<int>(a.published_closing));
  CHECK_TEST(b.published == 1 && b.published_closing == 0, "the copies of B");
  CHECK_TEST(relay.get_producer_stats(B2).published == 0, "an instance, which published nothing");
  CHECK_TEST(!relay.remove_instance(A), "B still publishes");
  relay.publish(B, make("b2"), 5);
  CHECK_TEST(relay.get_producer_stats(B).published == 2, "the counts of the others are kept after a close");
  relay.erase();
  CHECK_TEST(relay.get_producer_stats(B).published == 0 && relay.get_producer_stats(A).published == 0,
             "an erase resets the counts");
  // the closing mark ends with the instance: a later instance at the same address counts from the start
  relay.add_producer(A);
  relay.publish(A, make("a4"), 6);
  CHECK_TEST(relay.get_producer_stats(A).published_closing == 0, "a new instance isn't closing");
}

void test_limit() {
  td::UpdateRelay relay(3, BIG);
  relay.add_producer(A);
  Received received;
  for (int i = 1; i <= 5; i++) {
    relay.publish(A, make("u" + std::to_string(i)), static_cast<td::uint64>(i));
  }
  auto stats = relay.get_stats();
  CHECK_TEST(stats.size == 3 && stats.dropped == 2 && stats.published == 5, "the journal keeps at most its limit");
  auto taken = relay.subscribe(B, received.callback());
  CHECK_TEST((texts(taken) == std::vector<std::string>{"u1", "u2", "u3"}), "the first copies are kept");
  relay.publish(A, make("u6"), 6);
  CHECK_TEST((received.texts() == std::vector<std::string>{"u6"}), "a full journal still sends copies at once");
  CHECK_TEST(relay.get_stats().dropped == 3, "and counts them as not kept");
}

void test_two_bots_and_producer_index() {
  auto *relay1 = td::UpdateRelays::get(1001);
  auto *relay2 = td::UpdateRelays::get(1002);
  CHECK_TEST(relay1 != relay2 && relay1 == td::UpdateRelays::get(1001), "one relay per bot");
  CHECK_TEST(td::UpdateRelays::get_producer_relay(&A).relay == nullptr, "no instance publishes at first");
  td::UpdateRelays::set_producer_relay(&A, relay1, A);
  td::UpdateRelays::set_producer_relay(&B, relay2, B);
  CHECK_TEST(td::UpdateRelays::get_producer_relay(&A).relay == relay1 &&
                 td::UpdateRelays::get_producer_relay(&B).relay == relay2 &&
                 td::UpdateRelays::get_producer_relay(&A).id == A,
             "each instance publishes to the relay of its bot");
  Received received1;
  Received received2;
  relay1->subscribe(B2, received1.callback());
  relay2->subscribe(B2, received2.callback());
  td::UpdateRelays::get_producer_relay(&A).relay->publish(A, make("bot1"), 1);
  td::UpdateRelays::get_producer_relay(&B).relay->publish(B, make("bot2"), 2);
  CHECK_TEST((received1.texts() == std::vector<std::string>{"bot1"}) &&
                 (received2.texts() == std::vector<std::string>{"bot2"}),
             "the relays of two bots are isolated");
  td::UpdateRelays::set_producer_relay(&A, nullptr);
  td::UpdateRelays::set_producer_relay(&B, nullptr);
  CHECK_TEST(td::UpdateRelays::get_producer_relay(&A).relay == nullptr &&
                 td::UpdateRelays::get_producer_relay(&B).relay == nullptr,
             "the instances publish no more");
  // the relay, which an instance publishes to or consumes from, for its close
  CHECK_TEST(td::UpdateRelays::get_instance_relay(&A).relay == nullptr, "no instance relay at first");
  td::UpdateRelays::set_instance_relay(&A, relay1, A);
  td::UpdateRelays::set_producer_relay(&B2, relay2, B2);
  CHECK_TEST(td::UpdateRelays::get_instance_relay(&A).relay == relay1 &&
                 td::UpdateRelays::get_producer_relay(&A).relay == nullptr &&
                 td::UpdateRelays::get_producer_relay(&B2).relay == relay2,
             "an instance relay isn't a producer relay, and a change of the index is seen at once by the same thread");
  td::UpdateRelays::set_instance_relay(&A, nullptr);
  td::UpdateRelays::set_producer_relay(&B2, nullptr);
  CHECK_TEST(td::UpdateRelays::get_instance_relay(&A).relay == nullptr &&
                 td::UpdateRelays::get_producer_relay(&B2).relay == nullptr,
             "removed");
  // the Global of a closed instance can be reused by the next one, for example the second attempt of the next
  // instance: the relays identify instances by identifiers, which are never reused, so the copies of the failed attempt
  // aren't taken for the own copies of the second one
  auto id1 = td::UpdateRelays::new_instance_id();
  auto id2 = td::UpdateRelays::new_instance_id();
  td::UpdateRelays::set_producer_relay(&A, relay1, id1);
  td::UpdateRelays::set_producer_relay(&A, nullptr);
  td::UpdateRelays::set_producer_relay(&A, relay1, id2);
  CHECK_TEST(id1 != id2 && id1 != 0 && td::UpdateRelays::get_producer_relay(&A).id == id2,
             "a later instance at the same address has its own identifier");
  td::UpdateRelays::set_producer_relay(&A, nullptr);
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
      if (td::UpdateRelays::get_producer_relay(&producer).relay == relay) {
        found.fetch_add(1, std::memory_order_relaxed);
      }
    }
  });
  writer.join();
  reader.join();
  CHECK_TEST(td::UpdateRelays::get_producer_relay(&producer).relay == nullptr &&
                 td::UpdateRelays::get_producer_relay(&other).relay == relay,
             "the last value of each instance is read");
  td::UpdateRelays::set_producer_relay(&other, nullptr);
}

// P13: producers on real threads publish, while the consumer subscribes; every copy reaches the consumer exactly once,
// either taken from the journal or sent at once, and the copies of each producer in the order of their publication
void test_threads(int round) {
  const int PRODUCERS = 3;
  const int COPIES = 300;
  td::UpdateRelay relay(PRODUCERS * COPIES, BIG);
  td::uint64 producers[PRODUCERS];
  for (int p = 0; p < PRODUCERS; p++) {
    producers[p] = 100 + p;
    relay.add_producer(producers[p]);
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
        relay.publish(producers[p], make(std::to_string(p) + ":" + std::to_string(i)), static_cast<td::uint64>(p));
        published.fetch_add(1, std::memory_order_release);
      }
    });
  }
  threads.emplace_back([&] {
    while (published.load(std::memory_order_acquire) < subscribe_after) {
      std::this_thread::yield();
    }
    taken = relay.subscribe(B, received.callback());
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

void test_passed_seqs_equal_set() {
  std::set<int> reference;  // every seq, which a getDifference passed and whose container wasn't received
  td::PassedSeqRanges ranges;
  std::mt19937 random(2);
  auto next = [&](int limit) {
    return static_cast<int>(random() % static_cast<unsigned>(limit));
  };
  int seq = 0;
  int mismatch_count = 0;
  int passed_container_count = 0;
  int repeat_count = 0;
  size_t max_size = 0;
  for (int step = 0; step < 300000; step++) {
    switch (next(8)) {
      case 0:
      case 1: {  // a getDifference: the seq grows by 0-4
        int new_seq = seq + next(5);
        ranges.on_get_difference(seq, new_seq);
        for (int i = seq + 1; i <= new_seq; i++) {
          reference.insert(i);
        }
        seq = new_seq;
        break;
      }
      case 2:
        if (next(200) == 0) {  // a getDifference of a server, which is behind
          int new_seq = seq - next(10) < 0 ? 0 : seq - next(10);
          ranges.on_get_difference(seq, new_seq);
          reference.erase(reference.upper_bound(new_seq), reference.end());
          seq = new_seq;
        }
        break;
      case 3:
      case 4:  // a container in sequence
        seq++;
        break;
      default: {  // a container with an old seq: seq_begin-seq_end
        int seq_end = seq - next(60);
        int seq_begin = seq_end - (next(4) == 0 ? next(6) : 0);
        if (seq_begin < 1) {
          break;
        }
        auto it = reference.lower_bound(seq_begin);
        auto end = reference.upper_bound(seq_end);
        bool expected = it != end;
        reference.erase(it, end);
        mismatch_count += ranges.extract(seq_begin, seq_end) != expected;
        (expected ? passed_container_count : repeat_count)++;
      }
    }
    max_size = ranges.size() > max_size ? ranges.size() : max_size;
    if (ranges.size() == td::PassedSeqRanges::MAX_RANGES || step % 20000 == 19999) {
      // the containers of the far past come, before ranges are joined
      for (int i = 1; i <= seq; i++) {
        mismatch_count += ranges.extract(i, i) != (reference.erase(i) != 0);
      }
      mismatch_count += ranges.size() != 0;
    }
  }
  CHECK_TEST(mismatch_count == 0, "the passed seqs differ from the set in %d operations", mismatch_count);
  CHECK_TEST(passed_container_count > 10000 && repeat_count > 10000 && max_size > 100, "%d passed, %d repeats, %d",
             passed_container_count, repeat_count, static_cast<int>(max_size));
}

void test_passed_seqs_limit() {
  // every odd seq is passed by a getDifference, every even one is a received container
  constexpr int COUNT = 2 * static_cast<int>(td::PassedSeqRanges::MAX_RANGES);
  td::PassedSeqRanges ranges;
  size_t max_size = 0;
  for (int i = 0; i < COUNT; i++) {
    ranges.on_get_difference(2 * i, 2 * i + 1);
    max_size = ranges.size() > max_size ? ranges.size() : max_size;
  }
  CHECK_TEST(max_size == td::PassedSeqRanges::MAX_RANGES, "%d ranges", static_cast<int>(max_size));
  int lost_count = 0;
  int repeated_new_count = 0;
  int repeated_old_count = 0;
  for (int i = COUNT - 1; i >= 0; i--) {
    lost_count += !ranges.extract(2 * i + 1, 2 * i + 1);
    if (i > 0 && ranges.extract(2 * i, 2 * i)) {
      (i > COUNT / 2 + 1 ? repeated_new_count : repeated_old_count)++;
    }
  }
  CHECK_TEST(lost_count == 0, "%d passed seqs were forgotten", lost_count);
  CHECK_TEST(repeated_new_count == 0, "%d received seqs of the last ranges are passed", repeated_new_count);
  CHECK_TEST(repeated_old_count <= COUNT / 2 + 1 && ranges.size() == 0, "%d received seqs of the joined ranges",
             repeated_old_count);
}

// the permanent key of a bot and the expiration of a record, which count their uses
int64_t key_use_count = 0;
int64_t expiration_use_count = 0;
struct CountedKey {
  td::uint64 id;
  CountedKey(td::uint64 id) : id(id) {
  }
  bool operator<(const CountedKey &other) const {
    key_use_count++;
    return id < other.id;
  }
  bool operator==(const CountedKey &other) const {
    key_use_count++;
    return id == other.id;
  }
};
struct CountedExpiration {
  double time;
  explicit operator double() const {
    expiration_use_count++;
    return time;
  }
};
struct CountedSession {
  CountedExpiration tmp_auth_key_expires_at;
  int value;
};
using CountedTable = td::HandedOverSessionTable<CountedSession, CountedKey>;

void test_handed_over_sessions_equal_full_scan() {
  // the reference: every operation scans all records, as before
  std::map<std::pair<td::uint64, std::string>, std::pair<double, int>> reference;
  CountedTable table;
  std::mt19937 random(1);
  auto next = [&](int limit) {
    return static_cast<int>(random() % static_cast<unsigned>(limit));
  };
  double now = 0;
  int value = 0;
  int mismatch_count = 0;
  int expired_count = 0;
  for (int step = 0; step < 200000; step++) {
    td::uint64 bot = next(5);
    auto name = "Session:2:main#" + std::to_string(next(6));
    auto it = reference.find({bot, name});
    switch (next(5)) {
      case 0: {
        double expires_at = now + next(20);
        value++;
        reference[{bot, name}] = {expires_at, value};
        table.set({bot, name}, CountedSession{{expires_at}, value});
        break;
      }
      case 1: {
        auto *session = table.get({bot, name});
        if ((session == nullptr) != (it == reference.end()) ||
            (session != nullptr && session->value != it->second.second)) {
          mismatch_count++;
        } else if (session != nullptr) {
          // as a continuation, which changes the record in the table
          session->value = it->second.second = ++value;
        }
        break;
      }
      case 2:
        if (it != reference.end()) {
          reference.erase(it);
        }
        table.erase({bot, name});
        break;
      case 3: {
        std::vector<std::pair<std::string, int>> expected;
        for (auto &record : reference) {
          if (record.first.first == bot) {
            expected.emplace_back(record.first.second, record.second.second);
          }
        }
        std::vector<std::pair<std::string, int>> found;
        table.for_each(bot, [&](const std::string &session_name, CountedSession &session) {
          found.emplace_back(session_name, session.value);
        });
        mismatch_count += found != expected;
        break;
      }
      default: {
        now += next(3);
        std::map<int, double> expected;
        for (auto record = reference.begin(); record != reference.end();) {
          if (record->second.first <= now) {
            expected[record->second.second] = record->second.first;
            record = reference.erase(record);
          } else {
            ++record;
          }
        }
        std::map<int, double> found;
        double last_time = 0;
        table.erase_expired(now, [&](const CountedSession &session) {
          mismatch_count += session.tmp_auth_key_expires_at.time < last_time;
          last_time = session.tmp_auth_key_expires_at.time;
          found[session.value] = last_time;
        });
        expired_count += static_cast<int>(found.size());
        mismatch_count += found != expected;
      }
    }
    mismatch_count += table.size() != reference.size();
  }
  CHECK_TEST(mismatch_count == 0, "the table differs from the full scan in %d operations", mismatch_count);
  CHECK_TEST(expired_count > 1000, "only %d records expired", expired_count);
}

void test_handed_over_sessions_of_one_bot() {
  CountedTable table;
  constexpr int OTHER_BOTS = 5000;
  constexpr int SESSIONS = 20;
  constexpr td::uint64 BOT = 2500;
  auto name = [](int i) {
    return "Session:2:main#" + std::to_string(100 + i);
  };
  for (int bot = 0; bot < OTHER_BOTS; bot++) {
    for (int i = 0; i < SESSIONS && bot != BOT; i++) {
      table.set({static_cast<td::uint64>(bot), name(i)}, CountedSession{{1000.0 + bot}, bot});
    }
  }
  auto others = table.size();
  CHECK_TEST(others == (OTHER_BOTS - 1) * SESSIONS, "%d records of other bots", static_cast<int>(others));
  // the uses of the records by one operation; a full scan needs one for each of the 99980 records
  auto uses = [](const auto &operation) {
    key_use_count = expiration_use_count = 0;
    operation();
    return key_use_count + expiration_use_count;
  };
  constexpr int64_t MAX_USES = 200;
  int64_t max_uses = 0;
  int visited = 0;
  auto count = [&](const auto &operation, const char *text) {
    auto result = uses(operation);
    max_uses = result > max_uses ? result : max_uses;
    CHECK_TEST(result <= MAX_USES, "%s uses records %lld times", text, static_cast<long long>(result));
  };
  for (int i = 0; i < SESSIONS; i++) {
    count([&] { table.set({BOT, name(i)}, CountedSession{{10.0 + i}, i}); }, "a hand over");
  }
  count([&] { visited += table.get({BOT, name(3)}) != nullptr; }, "a continuation");
  count([&] { visited += table.get({BOT, "Session:2:main"}) == nullptr; }, "a continuation of nothing");
  count(
      [&] {
        table.for_each(BOT, [&](const std::string &, CountedSession &session) { visited += session.value < SESSIONS; });
      },
      "a sync of the keys");
  count([&] { table.for_each(BOT + OTHER_BOTS, [&](const std::string &, CountedSession &) { visited += 1000; }); },
        "a sync of the keys of a bot without records");
  count([&] { table.erase_expired(9.0, [&](const CountedSession &) { visited += 1000; }); }, "an expiration of nothing");
  count([&] { table.erase_expired(11.0, [&](const CountedSession &session) { visited += session.value < 2; }); },
        "an expiration of two records");
  count([&] { table.erase({BOT, name(5)}); }, "a close of the continuing Session");
  CHECK_TEST(visited == 2 + SESSIONS + 2, "visited %d", visited);
  CHECK_TEST(table.size() == others + SESSIONS - 3, "%d records left", static_cast<int>(table.size()));
  std::printf("the table of %d handed over sessions: at most %lld uses of records by an operation of one bot\n",
              static_cast<int>(others), static_cast<long long>(max_uses));
}

}  // namespace

int main() {
  test_passed_seqs_equal_set();
  test_passed_seqs_limit();
  test_handed_over_sessions_equal_full_scan();
  test_handed_over_sessions_of_one_bot();
  test_journal_then_direct();
  test_own_copies_and_second_attempt();
  test_end_of_instances();
  test_limit();
  test_producer_stats();
  test_second_attempt_after_close();
  test_second_attempt_after_failure_after_close();
  test_journal_stopped();
  test_take_over();
  test_journal_full();
  test_journal_bytes();
  test_journal_broken();
  test_other_instances();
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

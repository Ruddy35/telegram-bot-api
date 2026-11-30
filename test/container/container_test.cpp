//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Verification of td::Container after an overflow of the generation of a slot, which happens after 2^24 - 1 releases
// of the slot (td-patches/0002-container-retired-slots.patch): the slot is never reused, isn't counted or listed, and
// no identifier refers to it. Client::handlers_ reuses the same slot for every request while requests are sent one at
// a time, and graceful restarts wait for handlers_.empty().
//
// Usage: container-test
//
#include "td/utils/common.h"
#include "td/utils/Container.h"

#include <cstdio>
#include <string>
#include <utility>
#include <vector>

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

using Container = td::Container<td::unique_ptr<int>>;
using Id = Container::Id;

// the number of releases of a slot, after which its 32-bit generation overflows
constexpr td::uint64 SLOT_RELEASE_LIMIT = (static_cast<td::uint64>(1) << 24) - 1;

unsigned long long to_ull(Id id) {
  return static_cast<unsigned long long>(id);
}

td::uint64 get_slot(Id id) {
  return id >> 32;
}

std::string to_string(const std::vector<Id> &ids) {
  std::string result;
  for (auto id : ids) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), " %llx", to_ull(id));
    result += buf;
  }
  return result;
}

// checks that the container contains exactly the objects with the given identifiers, which are sorted by slot
void check_contents(Container &container, const std::vector<Id> &expected, const char *what) {
  CHECK_TEST(container.size() == expected.size(), "%s: %zu instead of %zu", what, container.size(), expected.size());
  CHECK_TEST(container.empty() == expected.empty(), "%s", what);
  auto ids = container.ids();
  CHECK_TEST(ids == expected, "%s:%s instead of%s", what, to_string(ids).c_str(), to_string(expected).c_str());
  size_t visited = 0;
  container.for_each([&](Id id, td::unique_ptr<int> &object) {
    visited++;
    // for example, NetQueryDelayer::tear_down dereferences every visited object
    CHECK_TEST(object != nullptr, "%s: no object with identifier %llx", what, to_ull(id));
  });
  CHECK_TEST(visited == expected.size(), "%s: %zu objects instead of %zu", what, visited, expected.size());
}

void test_identifiers() {
  std::printf("== identifiers before an overflow\n");
  Container container;
  auto a = container.create(td::make_unique<int>(1), 5);
  auto b = container.create(td::make_unique<int>(2));
  CHECK_TEST(a == 256 + 5 && b == (static_cast<Id>(1) << 32) + 256, "%llx %llx", to_ull(a), to_ull(b));
  CHECK_TEST(Container::type_from_id(a) == 5 && Container::type_from_id(b) == 0, "%llx %llx", to_ull(a), to_ull(b));
  check_contents(container, {a, b}, "two objects");
  container.erase(a);
  CHECK_TEST(container.get(a) == nullptr, "%llx", to_ull(a));
  auto c = container.create(td::make_unique<int>(3), 7);
  CHECK_TEST(c == 512 + 7, "the free slot is reused with the next generation: %llx", to_ull(c));
  check_contents(container, {c, b}, "after reuse");
  CHECK_TEST(*container.extract(b) == 2, "extract");
  container.erase(c);
  check_contents(container, {}, "after erase");
}

// objects are created and erased one at a time, like TDLib requests of a Client, which are sent one at a time
void test_overflow(td::uint8 type) {
  std::printf("== overflow of the generation of a slot with objects of the type %d\n", type);
  Container container;
  auto first_id = container.create(td::make_unique<int>(0), type);
  auto live_id = container.create(td::make_unique<int>(-1), type);  // lives during the whole test in the slot 1
  container.erase(first_id);

  Id previous_id = first_id;
  Id last_slot0_id = first_id;
  td::uint64 slot0_count = 0;
  td::uint64 other_slot = 0;
  for (td::uint64 i = 0; i < SLOT_RELEASE_LIMIT + 10; i++) {
    auto value = static_cast<int>(i);
    auto id = container.create(td::make_unique<int>(value), type);
    auto *object = container.get(id);
    // identifiers of a slot grow, so they never repeat
    bool is_ok = id != 0 && (get_slot(id) != get_slot(previous_id) || id > previous_id) &&
                 Container::type_from_id(id) == type && object != nullptr && **object == value &&
                 container.size() == 2 && container.get(previous_id) == nullptr;
    if (get_slot(id) == 0) {
      is_ok &= other_slot == 0;
      slot0_count++;
      last_slot0_id = id;
    } else {
      // after the overflow the slot 0 is never reused and every object takes a new slot 2, which is then reused
      is_ok &= get_slot(id) == 2 && (other_slot == 0 || other_slot == get_slot(id));
      other_slot = get_slot(id);
    }
    container.erase(id);
    is_ok &= container.size() == 1 && container.get(id) == nullptr;
    if (!is_ok) {
      CHECK_TEST(is_ok, "object %llu with identifier %llx, previous identifier %llx, size after erase %zu",
                 static_cast<unsigned long long>(i), to_ull(id), to_ull(previous_id), container.size());
      break;
    }
    previous_id = id;
  }
  std::printf("the slot 0 was used for %llu objects\n", static_cast<unsigned long long>(slot0_count + 1));
  CHECK_TEST(slot0_count + 1 == SLOT_RELEASE_LIMIT, "%llu", static_cast<unsigned long long>(slot0_count));
  CHECK_TEST(other_slot == 2, "objects must take a new slot after the overflow");
  check_contents(container, {live_id}, "after the overflow");

  // identifiers, which were issued for the slot 0, and the identifier, which matches its current generation
  Id retired_id = type;
  for (auto id : {first_id, last_slot0_id, retired_id}) {
    CHECK_TEST(container.get(id) == nullptr, "%llx", to_ull(id));
    container.erase(id);
  }
  check_contents(container, {live_id}, "after erase of identifiers of the retired slot");
  auto new_id = container.create(td::make_unique<int>(1), type);
  CHECK_TEST(get_slot(new_id) == 2, "the retired slot must not be reused: %llx", to_ull(new_id));
  check_contents(container, {live_id, new_id}, "after a new object");

  // retired slots are moved together with the other slots, so a moved-from container is empty and consistent
  Container moved_container(std::move(container));
  check_contents(container, {}, "a moved-from container");
  check_contents(moved_container, {live_id, new_id}, "a moved container");
  container = std::move(moved_container);
  check_contents(container, {live_id, new_id}, "after move assignment");

  container.erase(new_id);
  auto live_object = container.extract(live_id);
  CHECK_TEST(live_object != nullptr && *live_object == -1, "extract");
  check_contents(container, {}, "after erase of all objects");
  container.clear();
  check_contents(container, {}, "after clear");
  CHECK_TEST(container.create(td::make_unique<int>(1), type) == static_cast<Id>(256 + type), "after clear");
}

// the object keeps its slot, so its slot must never look retired
void test_reset_id() {
  std::printf("== reset_id during an overflow of the generation\n");
  Container container;
  auto id = container.create(td::make_unique<int>(1), 3);
  auto *object = container.get(id);
  for (td::uint64 i = 0; i < SLOT_RELEASE_LIMIT + 10; i++) {
    auto new_id = container.reset_id(id);
    bool is_ok = new_id != id && Container::type_from_id(new_id) == 3 && container.get(new_id) == object &&
                 container.get(id) == nullptr;
    if (!is_ok) {
      CHECK_TEST(is_ok, "reset %llu of identifier %llx returned %llx", static_cast<unsigned long long>(i), to_ull(id),
                 to_ull(new_id));
      break;
    }
    id = new_id;
  }
  check_contents(container, {id}, "after reset_id");
  container.erase(id);
  check_contents(container, {}, "after erase");
}

}  // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IOLBF, 0);  // keep the output if a check of td::Container aborts the test
  test_identifiers();
  test_overflow(0);
  test_overflow(1);
  test_reset_id();
  std::printf(failures == 0 ? "ALL CHECKS PASSED\n" : "%d CHECKS FAILED\n", failures);
  return failures == 0 ? 0 : 1;
}

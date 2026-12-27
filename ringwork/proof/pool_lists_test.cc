// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The thread pool's lists, for every order in which its threads can come.
#include "ringwork/pool_lists.h"

#include <array>
#include <cstddef>
#include <cstdint>

#include "absl/base/nullability.h"
#include "bedrock/proof/proved_test.h"
#include "gtest/gtest.h"
#include "ringwork/io.h"

namespace co {
namespace {

constexpr uint32_t kOperations = 3;

int NeverCalled() { return 0; }

// Where an operation is.
enum class Place : uint32_t { kOutside, kWaiting, kRunning, kAnswered };

// The operations that should be in a list, in its order.
struct Expected {
  // One more than there are, for the end of the test.
  std::array<Operation *absl_nullable, kOperations + 1> operations = {};
  size_t size = 0;

  void Add(Operation &operation) { operations.at(size++) = &operation; }
  void Remove(const Operation &operation) {
    size_t kept = 0;
    for (size_t i = 0; i < size; ++i) {
      if (operations.at(i) != &operation)
        operations.at(kept++) = operations.at(i);
    }
    size = kept;
  }
};

// Whether the links of `expected` are those of a list with these alone.
bool Linked(const Expected &expected) {
  bool linked = true;
  for (size_t i = 0; i < expected.size; ++i) {
    const Operation::InPool &links = expected.operations.at(i)->in_pool;
    const Operation *previous = i > 0 ? expected.operations.at(i - 1) : nullptr;
    const Operation *next =
        i + 1 < expected.size ? expected.operations.at(i + 1) : nullptr;
    linked = linked && links.previous == previous && links.next == next;
  }
  return linked;
}

// What the threads of a pool and of its Io do: each is one call of the lists,
// made under a lock.
enum class Action : uint32_t { kSubmit, kTake, kAnswer, kCancel, kFinish };

// Takes `action`, for the operation `chosen` if it is about one, in a pool
// whose operations are in `places`. They were added in the order of their
// numbers, which means nothing else.
[[gnu::noinline]] void Step(const std::array<Place, kOperations> &places,
                            Action action, size_t chosen, int result) {
  std::array<Operation, kOperations> operations = {
      Operation(NeverCalled), Operation(NeverCalled), Operation(NeverCalled)};
  WaitingOperations waiting;
  AnsweredOperations answered;
  Expected expected_waiting;
  Expected expected_answered;
  for (size_t i = 0; i < kOperations; ++i) {
    Operation &operation = operations.at(i);
    // Links that an earlier list left.
    operation.in_pool.previous = &operations.front();
    operation.in_pool.next = &operations.back();
    if (places.at(i) == Place::kWaiting) {
      waiting.Add(operation);
      expected_waiting.Add(operation);
    } else if (places.at(i) == Place::kAnswered) {
      EXPECT_EQ(answered.Add(operation, result), expected_answered.size == 0);
      expected_answered.Add(operation);
    }
  }

  Operation &operation = operations.at(chosen);
  Place place = places.at(chosen);
  if (action == Action::kSubmit && place == Place::kOutside) {
    waiting.Add(operation);
    expected_waiting.Add(operation);
  } else if (action == Action::kTake) {
    // The oldest, for a thread of the pool.
    Operation *taken = waiting.Take();
    EXPECT_TRUE(taken == expected_waiting.operations.front());
    if (taken != nullptr) expected_waiting.Remove(*taken);
    SOMETIMES(expected_waiting.size == 2);
  } else if (action == Action::kAnswer && place == Place::kRunning) {
    // The Io's thread is woken, unless it was already for an answer that it has
    // not taken.
    bool wake = answered.Add(operation, result);
    EXPECT_EQ(wake, expected_answered.size == 0);
    expected_answered.Add(operation);
  } else if (action == Action::kCancel && place != Place::kOutside) {
    bool withdrawn = waiting.Withdraw(operation);
    EXPECT_EQ(withdrawn, place == Place::kWaiting);
    if (withdrawn) expected_waiting.Remove(operation);
    SOMETIMES(withdrawn);
  } else if (action == Action::kFinish) {
    // Each that is answered, once and in order.
    OperationList all = answered.TakeAll();
    for (size_t i = 0; i < expected_answered.size; ++i) {
      Operation *finished = all.Take();
      EXPECT_TRUE(finished == expected_answered.operations.at(i));
      EXPECT_EQ(finished->in_pool.result, result);
    }
    EXPECT_TRUE(all.empty());
    SOMETIMES(expected_answered.size == 3);
    expected_answered.size = 0;
  }

  EXPECT_TRUE(Linked(expected_waiting));
  EXPECT_TRUE(Linked(expected_answered));
  size_t marked = 0;
  for (const Operation &each : operations) marked += each.in_pool.waits ? 1 : 0;
  EXPECT_EQ(marked, expected_waiting.size);
  // Both ends of each list are right too: one more goes behind the last, and
  // the first is the one that comes out.
  Operation one_more(NeverCalled);
  EXPECT_EQ(waiting.empty(), expected_waiting.size == 0);
  waiting.Add(one_more);
  expected_waiting.Add(one_more);
  EXPECT_TRUE(Linked(expected_waiting));
  EXPECT_TRUE(waiting.Take() == expected_waiting.operations.front());
  Operation another(NeverCalled);
  EXPECT_EQ(answered.Add(another, 0), expected_answered.size == 0);
  expected_answered.Add(another);
  EXPECT_TRUE(Linked(expected_answered));
  EXPECT_TRUE(answered.TakeAll().Take() ==
              expected_answered.operations.front());
}

// a == b, which the compiler does not learn from: it would put the unknown one
// for the known one in what depends on the answer.
[[clang::optnone, gnu::noinline]] bool Same(uint32_t a, uint32_t b) {
  return a == b;
}

// A step begins and ends with the same kind of state: up to three operations,
// each anywhere. So what holds for one step from any state holds for every
// sequence of them, and the threads of a pool do nothing else to its lists.
//
// The loops give each case values that are known, where crux would otherwise
// carry every pointer as a choice between all operations.
PROVED_TEST(PoolListsTest, AStepFromAnyStateLeavesTheOthersInOrder) {
  constexpr uint32_t kPlaces = 4;
  constexpr uint32_t kStates = kPlaces * kPlaces * kPlaces;
  constexpr uint32_t kActions = 5;
  uint32_t state = bedrock::Any32UpTo("state", kStates - 1);
  uint32_t action = bedrock::Any32UpTo("action", kActions - 1);
  uint32_t chosen = bedrock::Any32UpTo("chosen", kOperations - 1);
  int result = static_cast<int>(bedrock::Any32("result"));
  for (uint32_t s = 0; s < kStates; ++s) {
    if (!Same(s, state)) continue;
    std::array<Place, kOperations> places = {
        static_cast<Place>(s % kPlaces),
        static_cast<Place>(s / kPlaces % kPlaces),
        static_cast<Place>(s / kPlaces / kPlaces)};
    for (uint32_t a = 0; a < kActions; ++a) {
      for (uint32_t c = 0; c < kOperations; ++c) {
        if (Same(a, action) && Same(c, chosen)) {
          Step(places, static_cast<Action>(a), c, result);
        }
      }
    }
  }
}

}  // namespace
}  // namespace co

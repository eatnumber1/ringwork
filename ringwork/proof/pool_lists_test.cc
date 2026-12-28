// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The lists of Event and Inbox, for every order in which threads can come.
#include "ringwork/pool_lists.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "absl/base/nullability.h"
#include "bedrock/proof/proved_test.h"
#include "gtest/gtest.h"
#include "ringwork/io.h"

namespace co {
namespace {

constexpr uint32_t kOperations = 3;

int NeverCalled() { return 0; }

// Where an operation is. One that waited and is cancelled is kRunning until it
// is answered.
enum class Place : uint32_t {
  kOutside,
  kWaiting,
  kRunning,
  kAnswered,
  // In the list that FinishAnswered took out, and not finished yet.
  kTaken,
};

// The operations that should be in a list, in its order.
struct Expected {
  // One more than there are, for the end of the test. Those from `size` on are
  // null.
  std::array<Operation *absl_nullable, kOperations + 1> operations = {};
  // What each was answered with, in a list of answered ones.
  std::array<int, kOperations + 1> results = {};
  size_t size = 0;

  void Add(Operation &operation, int result = 0) {
    operations.at(size) = &operation;
    results.at(size++) = result;
  }
  void Remove(const Operation &operation) {
    Expected kept;
    for (size_t i = 0; i < size; ++i) {
      if (operations.at(i) != &operation)
        kept.Add(*operations.at(i), results.at(i));
    }
    *this = kept;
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

// Whether each operation of `expected` has the result that it was answered
// with.
bool HaveTheirResults(const Expected &expected) {
  bool right = true;
  for (size_t i = 0; i < expected.size; ++i) {
    right = right &&
            expected.operations.at(i)->in_pool.result == expected.results.at(i);
  }
  return right;
}

// What the threads of a pool and of its Io do to the lists. The last takes one
// operation from the list that kTakeAll took out, which only the Io's thread
// has: it does so without a lock, so the others come between, and so does what
// the operation resumes. Every other one is a call made under a lock.
enum class Action : uint32_t {
  kSubmit,
  kTake,
  kAnswer,
  kCancel,
  kTakeAll,
  kFinish,
};
constexpr uint32_t kPlaces = 5;
constexpr uint32_t kActions = 6;

// Whether `action` is about one operation, and not about whichever is first.
bool IsAboutOne(Action action) {
  return action == Action::kSubmit || action == Action::kAnswer ||
         action == Action::kCancel;
}

// Whether `action` can be taken, for the operation `chosen` if it is about one.
bool Applies(const std::array<Place, kOperations> &places, Action action,
             size_t chosen) {
  switch (action) {
    case Action::kSubmit:
      return places.at(chosen) == Place::kOutside;
    case Action::kAnswer:
      return places.at(chosen) == Place::kRunning;
    case Action::kCancel:
      return places.at(chosen) != Place::kOutside;
    case Action::kTakeAll:
      // One FinishAnswered ends before the next begins.
      for (Place place : places) {
        if (place == Place::kTaken) return false;
      }
      return true;
    case Action::kTake:
    case Action::kFinish:
      return true;
  }
}

// Takes `action`, which applies, for the operation `chosen` if it is about one,
// in a pool whose operations are in `places`. They were added in the order of
// their numbers, which means nothing else. `results` are what they return.
[[gnu::noinline]] void Step(const std::array<Place, kOperations> &places,
                            Action action, size_t chosen,
                            const std::array<int, kOperations> &results) {
  std::array<Operation, kOperations> operations = {
      Operation(NeverCalled), Operation(NeverCalled), Operation(NeverCalled)};
  WaitingOperations waiting;
  AnsweredOperations answered;
  Expected expected_waiting;
  Expected expected_answered;
  Expected expected_taken;
  for (size_t i = 0; i < kOperations; ++i) {
    Operation &operation = operations.at(i);
    // Links that an earlier list left.
    operation.in_pool.previous = &operations.front();
    operation.in_pool.next = &operations.back();
    if (places.at(i) == Place::kTaken) {
      EXPECT_EQ(answered.Add(operation, results.at(i)),
                expected_taken.size == 0);
      expected_taken.Add(operation, results.at(i));
    }
  }
  OperationList taken = answered.TakeAll();
  for (size_t i = 0; i < kOperations; ++i) {
    Operation &operation = operations.at(i);
    if (places.at(i) == Place::kWaiting) {
      waiting.Add(operation);
      expected_waiting.Add(operation);
    } else if (places.at(i) == Place::kAnswered) {
      EXPECT_EQ(answered.Add(operation, results.at(i)),
                expected_answered.size == 0);
      expected_answered.Add(operation, results.at(i));
    }
  }

  Operation &operation = operations.at(chosen);
  if (action == Action::kSubmit) {
    waiting.Add(operation);
    expected_waiting.Add(operation);
  } else if (action == Action::kTake) {
    // The oldest, for a thread of the pool.
    Operation *oldest = waiting.Take();
    EXPECT_TRUE(oldest == expected_waiting.operations.front());
    if (oldest != nullptr) expected_waiting.Remove(*oldest);
    SOMETIMES(expected_waiting.size == 2);
  } else if (action == Action::kAnswer) {
    // The Io's thread is woken, unless it was already for an answer that it has
    // not taken.
    bool wake = answered.Add(operation, results.at(chosen));
    EXPECT_EQ(wake, expected_answered.size == 0);
    expected_answered.Add(operation, results.at(chosen));
    SOMETIMES(wake && expected_taken.size == 2);
  } else if (action == Action::kCancel) {
    bool withdrawn = waiting.Withdraw(operation);
    EXPECT_EQ(withdrawn, places.at(chosen) == Place::kWaiting);
    if (withdrawn) expected_waiting.Remove(operation);
    SOMETIMES(withdrawn);
  } else if (action == Action::kTakeAll) {
    taken = answered.TakeAll();
    expected_taken = expected_answered;
    expected_answered = Expected();
    SOMETIMES(expected_taken.size == 3);
  } else if (action == Action::kFinish) {
    // The one that was answered first, or none.
    Operation *finished = taken.Take();
    EXPECT_TRUE(finished == expected_taken.operations.front());
    if (finished != nullptr) expected_taken.Remove(*finished);
    SOMETIMES(expected_taken.size == 1 && expected_answered.size == 1);
  }

  EXPECT_TRUE(Linked(expected_waiting));
  EXPECT_TRUE(Linked(expected_answered));
  EXPECT_TRUE(Linked(expected_taken));
  EXPECT_TRUE(HaveTheirResults(expected_answered));
  EXPECT_TRUE(HaveTheirResults(expected_taken));
  size_t marked = 0;
  for (const Operation &each : operations) marked += each.in_pool.waits ? 1 : 0;
  EXPECT_EQ(marked, expected_waiting.size);

  // Both ends of each list are right too: one more goes behind the last, and
  // the first is the one that comes out.
  EXPECT_EQ(waiting.empty(), expected_waiting.size == 0);
  Operation one_waits(NeverCalled);
  waiting.Add(one_waits);
  Expected longer_waiting = expected_waiting;
  longer_waiting.Add(one_waits);
  EXPECT_TRUE(Linked(longer_waiting));
  EXPECT_TRUE(waiting.Take() == longer_waiting.operations.front());

  Operation one_answered(NeverCalled);
  EXPECT_EQ(answered.Add(one_answered, 0), expected_answered.size == 0);
  Expected longer_answered = expected_answered;
  longer_answered.Add(one_answered);
  EXPECT_TRUE(Linked(longer_answered));
  EXPECT_TRUE(answered.TakeAll().Take() == longer_answered.operations.front());

  // Nothing is added to this one, so its last has only to be the last.
  EXPECT_EQ(taken.empty(), expected_taken.size == 0);
  EXPECT_TRUE(taken.Take() == expected_taken.operations.front());
}

// a == b, which the compiler does not learn from: it would put the unknown one
// for the known one in what depends on the answer.
[[clang::optnone, gnu::noinline]] bool Same(uint32_t a, uint32_t b) {
  return a == b;
}

// A step begins and ends with the same kind of state: up to three operations,
// each anywhere. So what holds for one step from any state holds for every
// sequence of them, and an Event and an Inbox do nothing else to theirs.
//
// Not covered:
// - More than three operations. A call reads and writes the one that it is
//   about, that one's neighbours and the ends of the list, which three have.
// - That the locks are held, and that no thread sleeps while there is an
// answer.
//   Clang's thread-safety analysis has the first. event_test and pool_test run
//   real threads, which ThreadSanitizer can watch.
// - The call that wakes the Io's thread: here is only when it is made.
// - The rest of Event and Inbox, which event_test runs.
//
// The loops give each case values that are known, where crux would otherwise
// carry every pointer as a choice between all operations.
PROVED_TEST(PoolListsTest, AStepFromAnyStateLeavesTheOthersInOrder) {
  uint32_t least = bedrock::Any32UpTo("one place", kPlaces - 1);
  uint32_t middle = bedrock::Any32UpTo("another place", kPlaces - 1);
  uint32_t most = bedrock::Any32UpTo("a third place", kPlaces - 1);
  // The operations are numbered in the order of their places. They differ in
  // their numbers alone, and the lists compare no pointer but with null, so any
  // state is one of these with other numbers.
  if (least > middle) std::swap(least, middle);
  if (middle > most) std::swap(middle, most);
  if (least > middle) std::swap(least, middle);
  uint32_t any_action = bedrock::Any32UpTo("action", kActions - 1);
  uint32_t any_chosen = bedrock::Any32UpTo("chosen", kOperations - 1);
  // Any, and no two alike.
  uint32_t result = bedrock::Any32("result");
  std::array<int, kOperations> results = {static_cast<int>(result),
                                          static_cast<int>(result + 1),
                                          static_cast<int>(result + 2)};
  for (uint32_t state = 0; state < kPlaces * kPlaces * kPlaces; ++state) {
    std::array<uint32_t, kOperations> numbers = {
        state % kPlaces, state / kPlaces % kPlaces, state / kPlaces / kPlaces};
    if (numbers.at(0) > numbers.at(1) || numbers.at(1) > numbers.at(2))
      continue;
    if (!Same(numbers.at(0), least) || !Same(numbers.at(1), middle) ||
        !Same(numbers.at(2), most)) {
      continue;
    }
    std::array<Place, kOperations> places = {static_cast<Place>(numbers.at(0)),
                                             static_cast<Place>(numbers.at(1)),
                                             static_cast<Place>(numbers.at(2))};
    for (uint32_t a = 0; a < kActions; ++a) {
      if (!Same(a, any_action)) continue;
      Action action = static_cast<Action>(a);
      for (uint32_t chosen = 0; chosen < kOperations; ++chosen) {
        if (!Applies(places, action, chosen)) continue;
        // One that is about none is taken once, whatever is chosen.
        if (IsAboutOne(action) ? Same(chosen, any_chosen) : chosen == 0)
          Step(places, action, chosen, results);
      }
    }
  }
}

}  // namespace
}  // namespace co

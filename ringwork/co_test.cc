// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/co.h"

#include <array>
#include <cerrno>
#include <concepts>
#include <cstddef>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/btree_set.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/status.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/status_macros.h"
#include "ringwork/testonly/choices.h"
#include "ringwork/testonly/fake_io.h"
#include "ringwork/turns.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Le;
using ::testing::Not;
using ::testing::Optional;

using Number = absl::StatusOr<int>;

Co<Number> Answer(int answer) {
  co_return co_await Blocking([&] { return answer; });
}

int ErrnoOf(const absl::Status &status) {
  return bedrock::StatusToErrno(status);
}

TEST(CoTest, GivesWhatTheCallAnswers) {
  FakeIo io;
  Request<Number> request(io, Answer(7));
  EXPECT_THAT(io.in_flight(), Eq(0));
  request.Start();
  ASSERT_THAT(io.in_flight(), Eq(1));
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  io.Finish(0);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(7)));
}

TEST(CoTest, GivesTheErrnoThatTheCallAnswers) {
  FakeIo io;
  Request<Number> request(io, Answer(-ENOENT));
  request.Start();
  io.Finish(0);
  ASSERT_TRUE(request.result().has_value());
  EXPECT_THAT(ErrnoOf(request.result()->status()), Eq(ENOENT));
}

Co<size_t> LengthOf(const std::string &text) {
  // The text is read after the wait.
  (void)co_await Answer(0);
  co_return text.size();
}
Co<size_t> LengthOfTemporary() {
  co_return co_await LengthOf(std::string(100, 'x'));
}

TEST(CoTest, ATemporaryArgumentLivesUntilTheEnd) {
  FakeIo io;
  Request<size_t> request(io, LengthOfTemporary());
  request.Start();
  io.Finish(0);
  EXPECT_THAT(request.result(), Optional(100));
}

// A variable of one of these could only be awaited if it moved or was copied
// into the co_await.
template <typename T>
constexpr bool kStaysPut =
    !std::move_constructible<T> && !std::is_move_assignable_v<T>;
static_assert(kStaysPut<Co<int>>);
static_assert(kStaysPut<ShieldedCo<int>>);
static_assert(kStaysPut<CancellableCo<int>>);
static_assert(kStaysPut<CoGroup<int, int>>);
static_assert(kStaysPut<Blocking>);

Co<int> AwaitManyTimes(int times) {
  int sum = 0;
  for (int i = 0; i < times; ++i) {
    Number one = co_await Answer(1);
    sum += one.value_or(0);
  }
  co_return sum;
}

TEST(CoTest, ALoopDoesNotDeepenTheStack) {
  // Far more frames than a stack holds.
  constexpr int kTimes = 1'000'000;
  FakeIo io;
  io.FinishAtOnce();
  Request<int> request(io, AwaitManyTimes(kTimes));
  request.Start();
  while (io.turns().any_put_off()) io.turns().RunPutOff();
  EXPECT_THAT(request.result(), Optional(kTimes));
}

// Where the stack is while a child runs.
Co<const void *absl_nonnull> StackOfAChild() {
  co_return __builtin_frame_address(0);
}
Co<int> CountStacks(int times) {
  absl::btree_set<const void *> stacks;
  for (int i = 0; i < times; ++i) stacks.insert(co_await StackOfAChild());
  co_return static_cast<int>(stacks.size());
}

// The loop above gives the stack back after each turn. This is within one.
TEST(CoTest, ATurnDoesNotDeepenTheStack) {
  constexpr int kTimes = 50;
  FakeIo io;
  Request<int> request(io, CountStacks(kTimes));
  request.Start();
  EXPECT_THAT(request.result(), Optional(1));
}

// Ways to go on without end though nothing waits.
enum class Endless { kTasks, kOperations, kGroups, kValues };

Co<int> Nothing() { co_return 0; }
Generator<int> Zeros() {
  while (true) co_yield 0;
}
Co<int> GoOnUntil(const bool &stop, Endless way) {
  int sum = 0;
  Generator<int> zeros = Zeros();
  while (!stop) {
    switch (way) {
      case Endless::kTasks:
        sum += co_await Nothing();
        break;
      case Endless::kOperations: {
        Number zero = co_await Blocking([] { return 0; });
        if (zero.ok()) sum += *zero;
        break;
      }
      case Endless::kGroups: {
        std::tuple<int, int> zero = co_await WhenAll(Nothing(), Nothing());
        sum += std::get<0>(zero);
        break;
      }
      case Endless::kValues:
        sum += *co_await zeros.Next();
        break;
    }
  }
  co_return sum;
}

// Not a proof: crux runs a loop to its end, and these have none. co_proof_test
// has one of tasks that ends.
void ExpectTurns(Endless way, bool cancelled) {
  SCOPED_TRACE(static_cast<int>(way));
  FakeIo io;
  io.FinishAtOnce();
  bool stop = false;
  Request<int> request(io, GoOnUntil(stop, way));
  // Its operations then end at once with ECANCELED.
  if (cancelled) request.Cancel();
  request.Start();
  // The next turn ends as the first did.
  for (int turn = 0; turn < 2; ++turn) {
    EXPECT_THAT(request.result(), Eq(std::nullopt));
    ASSERT_TRUE(io.turns().any_put_off());
    io.turns().RunPutOff();
  }
  stop = true;
  io.turns().RunPutOff();
  EXPECT_THAT(request.result(), Optional(0));
  EXPECT_FALSE(io.turns().any_put_off());
}

TEST(TurnsTest, GiveTheThreadBackThoughNothingWaits) {
  for (Endless way : {Endless::kTasks, Endless::kOperations, Endless::kGroups,
                      Endless::kValues}) {
    ExpectTurns(way, /*cancelled=*/false);
  }
}
TEST(TurnsTest, GiveTheThreadBackInACancelledRequest) {
  ExpectTurns(Endless::kOperations, /*cancelled=*/true);
}

// Awaiting itself is what it is for.
// NOLINTNEXTLINE(misc-no-recursion)
Co<Number> GroupsInGroups(int depth, int &started, int &ended) {
  ++started;
  if (depth == 0) co_return co_await Blocking([] { return 0; });
  auto [inner] = co_await WhenAll(GroupsInGroups(depth - 1, started, ended));
  ++ended;
  co_return inner;
}

// No proof tried: like the one above, a turn has too many steps for crux.
TEST(TurnsTest, CountTheStartsAndTheEndsOfGroups) {
  constexpr int kMost = Turns::kHandovers + 1;
  constexpr int kDepth = 3 * kMost;
  FakeIo io;
  int started = 0;
  int ended = 0;
  Request<Number> request(io, GroupsInGroups(kDepth, started, ended));
  request.Start();
  EXPECT_THAT(started, Le(kMost));
  while (io.turns().any_put_off()) io.turns().RunPutOff();
  EXPECT_THAT(started, Eq(kDepth + 1));
  io.FinishWith(0, 0);
  EXPECT_THAT(ended, Le(kMost));
  while (io.turns().any_put_off()) io.turns().RunPutOff();
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(0)));
}

Co<int> StartOthers(FakeIo &io, const bool &stop) {
  int sum = 0;
  while (!stop) {
    Request<int> other(io, Nothing());
    other.Start();
    sum += co_await Nothing();
  }
  co_return sum;
}

// Not a proof, like the one above. A start that began a new turn would keep
// this one from ever ending.
TEST(TurnsTest, OneWithinAnotherIsPartOfIt) {
  FakeIo io;
  bool stop = false;
  Request<int> request(io, StartOthers(io, stop));
  request.Start();
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  stop = true;
  io.turns().RunPutOff();
  EXPECT_THAT(request.result(), Optional(0));
}

// Not a proof: it takes a turn's worth of operations to get there. FakeIo dies
// of a cancellation of what is finished.
TEST(TurnsTest, ACancellationPassesByWhatIsFinishedAndPutOff) {
  FakeIo io;
  io.FinishAtOnce();
  bool stop = false;
  Request<int> request(io, GoOnUntil(stop, Endless::kOperations));
  request.Start();
  request.Cancel();
  stop = true;
  io.turns().RunPutOff();
  EXPECT_THAT(request.result(), Optional(0));
}

// Notes that it had a turn, in two of them.
Co<int> NoteTurns(int number, std::vector<int> &turns) {
  int sum = 0;
  for (unsigned i = 0; i < Turns::kHandovers; ++i) {
    if (turns.empty() || turns.back() != number) turns.push_back(number);
    sum += co_await Nothing();
  }
  co_return sum;
}

// Not a proof: the order does not depend on a value.
TEST(TurnsTest, TheOldestGoesFirst) {
  FakeIo io;
  std::vector<int> turns;
  Request<int> first(io, NoteTurns(1, turns));
  Request<int> second(io, NoteTurns(2, turns));
  first.Start();
  second.Start();
  io.turns().RunPutOff();
  EXPECT_THAT(turns, ElementsAre(1, 2, 1, 2));
}

TEST(CancelTest, AsksForAnEarlyEndAndStillWaits) {
  FakeIo io;
  Request<Number> request(io, Answer(7));
  request.Start();
  EXPECT_FALSE(io.cancelled(0));
  request.Cancel();
  ASSERT_THAT(io.in_flight(), Eq(1));
  EXPECT_TRUE(io.cancelled(0));
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  io.FinishWith(0, -ECANCELED);
  ASSERT_TRUE(request.result().has_value());
  EXPECT_THAT(ErrnoOf(request.result()->status()), Eq(ECANCELED));
}

TEST(CancelTest, NothingIsStartedAfterIt) {
  FakeIo io;
  Request<Number> request(io, Answer(7));
  request.Cancel();
  request.Start();
  EXPECT_THAT(io.in_flight(), Eq(0));
  ASSERT_TRUE(request.result().has_value());
  EXPECT_THAT(ErrnoOf(request.result()->status()), Eq(ECANCELED));
}

// Something like a file system's change: `changed` is what the kernel has, and
// `recorded` what we wrote down of it.
struct Change {
  bool changed = false;
  bool recorded = false;
};
Co<Number> ChangeAndRecord(Change &change) {
  Number changed = co_await Blocking([&] {
    change.changed = true;
    return 0;
  });
  CO_RETURN_IF_ERROR(changed.status());
  co_return co_await Blocking([&] {
    change.recorded = true;
    return 0;
  });
}
Co<Number> LookThenChange(Change &change) {
  CO_RETURN_IF_ERROR((co_await Answer(0)).status());
  if (co_await IsCancelled()) co_return absl::CancelledError();
  co_return co_await Shielded(ChangeAndRecord(change));
}

TEST(CancelTest, IsSeenByACoroutineThatAsks) {
  FakeIo io;
  Change change;
  Request<Number> request(io, LookThenChange(change));
  request.Start();
  request.Cancel();
  // The look was too late to stop.
  io.Finish(0);
  EXPECT_THAT(io.in_flight(), Eq(0));
  ASSERT_TRUE(request.result().has_value());
  EXPECT_TRUE(absl::IsCancelled(request.result()->status()));
}

TEST(CoTest, AnotherIoMayCarryACallOut) {
  FakeIo writer;
  FakeIo io;
  auto write = [&]() -> Co<Number> {
    co_return co_await Blocking(writer, [] { return 7; });
  };
  Request<Number> request(io, write());
  request.Start();
  EXPECT_THAT(io.in_flight(), Eq(0));
  ASSERT_THAT(writer.in_flight(), Eq(1));
  request.Cancel();
  EXPECT_TRUE(writer.cancelled(0));
  writer.Finish(0);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(7)));
}

// Runs `request` with every order of its operations and a cancellation at any
// one point or none.
template <typename T>
void RunSomeWay(Choices &choices, FakeIo &io, Request<T> &request) {
  bool cancelled = false;
  auto maybe_cancel = [&] {
    if (cancelled || choices.Pick(2) == 0) return;
    cancelled = true;
    request.Cancel();
  };
  maybe_cancel();
  request.Start();
  while (io.in_flight() > 0) {
    maybe_cancel();
    io.Finish(choices.Pick(io.in_flight()));
  }
}

TEST(ShieldedTest, AChangeIsRecordedWheneverTheRequestIsCancelled) {
  int changed = 0;
  int unchanged = 0;
  Choices choices;
  do {
    FakeIo io;
    if (choices.Pick(2) == 1) io.FinishAtOnce();
    Change change;
    Request<Number> request(io, LookThenChange(change));
    RunSomeWay(choices, io, request);
    ASSERT_TRUE(request.result().has_value());
    EXPECT_THAT(change.recorded, Eq(change.changed));
    EXPECT_THAT(request.result()->ok(), Eq(change.changed));
    ++(change.changed ? changed : unchanged);
  } while (choices.Next());
  EXPECT_THAT(changed, Not(Eq(0)));
  EXPECT_THAT(unchanged, Not(Eq(0)));
}

TEST(ShieldedTest, StartsThoughTheRequestIsCancelled) {
  auto look_then_shield = []() -> Co<Number> {
    Number looked = co_await Answer(1);
    EXPECT_THAT(ErrnoOf(looked.status()), Eq(ECANCELED));
    co_return co_await Shielded(Answer(2));
  };
  FakeIo io;
  Request<Number> request(io, look_then_shield());
  request.Cancel();
  request.Start();
  ASSERT_THAT(io.in_flight(), Eq(1));
  io.Finish(0);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(2)));
}

// One task that `source` may cancel, and then another of the same coroutine.
Co<std::tuple<Number, Number>> OneThenAnother(CancelSource &source) {
  Number one = co_await Cancellable(source, Answer(1));
  Number other = co_await Answer(2);
  co_return std::tuple(one, other);
}

TEST(CancelSourceTest, DoesNothingAfterItsTask) {
  FakeIo io;
  CancelSource source;
  {
    Request<std::tuple<Number, Number>> request(io, OneThenAnother(source));
    request.Start();
    io.Finish(0);
    source.Cancel();
    EXPECT_FALSE(io.cancelled(0));
    io.Finish(0);
    EXPECT_THAT(std::get<1>(*request.result()), IsOkAndHolds(2));
  }
  // The address sanitizer sees a use of the scope, which is gone.
  source.Cancel();
}

TEST(CancelSourceTest, TheRequestCancelsItsTaskToo) {
  FakeIo io;
  CancelSource source;
  Request<std::tuple<Number, Number>> request(io, OneThenAnother(source));
  request.Start();
  request.Cancel();
  EXPECT_TRUE(io.cancelled(0));
  io.FinishWith(0, -ECANCELED);
  EXPECT_THAT(io.in_flight(), Eq(0));
}

// Reads as getdents64 is used: a buffer of numbers at a time, up to `end`, and
// EIO for the buffer that begins at `broken`.
Generator<int> CountTo(int end, int broken) {
  int at = 0;
  while (true) {
    std::array<int, 3> buffer{};
    Number filled = co_await Blocking([&] {
      if (at == broken) return -EIO;
      int count = 0;
      for (int &slot : buffer) {
        if (at < end) {
          slot = at++;
          ++count;
        }
      }
      return count;
    });
    CO_RETURN_IF_ERROR(filled.status());
    if (*filled == 0) co_return absl::OkStatus();
    for (int i = 0; i < *filled; ++i) {
      co_yield buffer.at(static_cast<size_t>(i));
    }
  }
}

struct Listed {
  std::vector<int> numbers;
  absl::Status end;
};
Co<Listed> ListAll(int end, int broken) {
  Listed listed;
  Generator<int> numbers = CountTo(end, broken);
  while (const int *number = co_await numbers.Next()) {
    listed.numbers.push_back(*number);
  }
  listed.end = numbers.status();
  co_return listed;
}
Co<int> FirstOf(int end) {
  Generator<int> numbers = CountTo(end, -1);
  const int *number = co_await numbers.Next();
  co_return number == nullptr ? -1 : *number;
}

TEST(GeneratorTest, GivesEveryValueInOrder) {
  FakeIo io;
  Request<Listed> request(io, ListAll(5, -1));
  request.Start();
  // Two buffers and the empty one, each asked for once the last is used up.
  for (int i = 0; i < 3; ++i) {
    ASSERT_THAT(io.in_flight(), Eq(1));
    io.Finish(0);
  }
  ASSERT_TRUE(request.result().has_value());
  EXPECT_THAT(request.result()->numbers, ElementsAre(0, 1, 2, 3, 4));
  EXPECT_THAT(request.result()->end, IsOk());
}

TEST(GeneratorTest, AnErrorComesAfterTheValuesBeforeIt) {
  FakeIo io;
  io.FinishAtOnce();
  Request<Listed> request(io, ListAll(5, 3));
  request.Start();
  ASSERT_TRUE(request.result().has_value());
  EXPECT_THAT(request.result()->numbers, ElementsAre(0, 1, 2));
  EXPECT_THAT(ErrnoOf(request.result()->end), Eq(EIO));
}

TEST(GeneratorTest, IsCancelledWithTheOneThatAsks) {
  FakeIo io;
  Request<Listed> request(io, ListAll(5, -1));
  request.Start();
  request.Cancel();
  EXPECT_TRUE(io.cancelled(0));
  io.Finish(0);
  ASSERT_TRUE(request.result().has_value());
  EXPECT_THAT(request.result()->numbers, ElementsAre(0, 1, 2));
  EXPECT_THAT(ErrnoOf(request.result()->end), Eq(ECANCELED));
}

TEST(GeneratorTest, MayBeDroppedBeforeItsEnd) {
  FakeIo io;
  io.FinishAtOnce();
  Request<int> request(io, FirstOf(5));
  request.Start();
  EXPECT_THAT(request.result(), Optional(0));
}

Co<std::tuple<Number, Number>> Both(int first, int second) {
  co_return co_await WhenAll(Answer(first), Answer(second));
}

TEST(WhenAllTest, RunsTheTasksSideBySide) {
  FakeIo io;
  Request<std::tuple<Number, Number>> request(io, Both(1, 2));
  request.Start();
  ASSERT_THAT(io.in_flight(), Eq(2));
  io.Finish(1);
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  io.Finish(0);
  ASSERT_TRUE(request.result().has_value());
  EXPECT_THAT(std::get<0>(*request.result()), IsOkAndHolds(1));
  EXPECT_THAT(std::get<1>(*request.result()), IsOkAndHolds(2));
}

TEST(WhenAllTest, StartsNothingInACancelledRequest) {
  FakeIo io;
  Request<std::tuple<Number, Number>> request(io, Both(1, 2));
  request.Cancel();
  request.Start();
  EXPECT_THAT(io.in_flight(), Eq(0));
  ASSERT_TRUE(request.result().has_value());
  EXPECT_THAT(ErrnoOf(std::get<0>(*request.result()).status()), Eq(ECANCELED));
  EXPECT_THAT(ErrnoOf(std::get<1>(*request.result()).status()), Eq(ECANCELED));
}

TEST(WhenAllTest, AnErrorStartsNoOther) {
  FakeIo io;
  io.FinishAtOnce();
  Request<std::tuple<Number, Number>> request(io, Both(-EIO, 2));
  request.Start();
  ASSERT_TRUE(request.result().has_value());
  EXPECT_THAT(ErrnoOf(std::get<1>(*request.result()).status()), Eq(ECANCELED));
}

Co<Number> AfterAGroup(bool &group_failed) {
  const auto [first, second] = co_await WhenAll(Answer(-EIO), Answer(2));
  group_failed = !first.ok();
  co_return co_await Answer(3);
}

TEST(WhenAllTest, AnErrorDoesNotCancelTheRequest) {
  FakeIo io;
  io.FinishAtOnce();
  bool group_failed = false;
  Request<Number> request(io, AfterAGroup(group_failed));
  request.Start();
  EXPECT_TRUE(group_failed);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(3)));
}

Co<std::tuple<Number, Number>> TwoChanges(Change &first, Change &second) {
  co_return co_await WhenAll(LookThenChange(first), LookThenChange(second));
}

TEST(WhenAllTest, EndsInEveryOrderAndWheneverCancelled) {
  Choices choices;
  do {
    FakeIo io;
    Change first;
    Change second;
    Request<std::tuple<Number, Number>> request(io, TwoChanges(first, second));
    RunSomeWay(choices, io, request);
    ASSERT_TRUE(request.result().has_value());
    EXPECT_THAT(first.recorded, Eq(first.changed));
    EXPECT_THAT(second.recorded, Eq(second.changed));
    EXPECT_THAT(std::get<0>(*request.result()).ok(), Eq(first.changed));
    EXPECT_THAT(std::get<1>(*request.result()).ok(), Eq(second.changed));
  } while (choices.Next());
}

}  // namespace
}  // namespace co

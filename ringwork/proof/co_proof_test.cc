// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What holds for every answer of the kernel: crux-llvm proves it, and gtest
// runs it. The order of the answers and the moment of a cancellation are fixed
// for each proof, because leaving them open is more than crux can hold.
//
// Not covered: the ring, OnRing and Blocking's own call; an Io that finishes in
// Submit; more than two operations at a time; a cancellation at another moment;
// and a coroutine that is dropped before its end. co_test and ring_test run
// some of each.
// include-cleaner attributes EUCLEAN to this header, not <cerrno>.
#include <asm-generic/errno.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/status.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/io.h"
#include "ringwork/status_macros.h"
#include "ringwork/turns.h"

namespace co {
namespace {

using ::bedrock::Any32;
using ::bedrock::Any32UpTo;
using ::bedrock::Either;

using Number = absl::StatusOr<int>;

// An Io for at most two operations at a time. FakeIo has a vector, which would
// be proved too.
class TwoAtATime final : public Io {
 public:
  std::optional<int> Submit(Operation &operation) override {
    EXPECT_TRUE(in_flight_ < 2);
    entries_.at(in_flight_++) = {.operation = &operation};
    return std::nullopt;
  }
  void Cancel(Operation &operation) override {
    for (Entry &entry : entries_) {
      if (entry.operation == &operation) entry.cancelled = true;
    }
  }

  // Nothing here is answered by another thread.
  Inbox &inbox() override { __builtin_trap(); }

  size_t in_flight() const { return in_flight_; }
  bool cancelled(size_t index) const { return entries_.at(index).cancelled; }
  void FinishWith(size_t index, int result) {
    Operation *const operation = entries_.at(index).operation;
    if (index == 0) entries_[0] = entries_[1];
    entries_[1] = {};
    --in_flight_;
    operation->Finish(result);
  }

 private:
  struct Entry {
    Operation *absl_nullable operation = nullptr;
    bool cancelled = false;
  };
  std::array<Entry, 2> entries_ = {};
  size_t in_flight_ = 0;
};

// A value, or -errno.
int AnyAnswer(const void *absl_nonnull fails, const void *absl_nonnull name) {
  if (Either(fails)) return -1 - static_cast<int>(Any32UpTo(name, 4094));
  return static_cast<int>(Any32UpTo(name, 0x7fffffff));
}

// The answer comes from the Io.
Co<Number> Step() {
  co_return co_await Blocking([] { return 0; });
}

PROVED_TEST(AnswerProof, EachIsAValueOrAnErrno) {
  constexpr int kLeastErrno = -4095;
  TwoAtATime io;
  int answer = static_cast<int>(Any32("answer"));
  Request<Number> request(io, Step());
  request.Start();
  io.FinishWith(0, answer);
  const std::optional<Number> &result = request.result();
  EXPECT_TRUE(result.has_value());
  if (!result.has_value()) return;
  if (answer >= 0) {
    EXPECT_TRUE(*result == Number(answer));
  } else {
    int error = answer < kLeastErrno ? EUCLEAN : -answer;
    EXPECT_TRUE(bedrock::StatusToErrno(result->status()) == error);
  }
  SOMETIMES(answer >= 0);
  SOMETIMES(answer < kLeastErrno);
}

// Something like a file system's change: `changed` is what the kernel has, and
// `recorded` what we wrote down of it.
struct Change {
  bool changed = false;
  bool recorded = false;
};
Co<Number> ChangeAndRecord(Change &change) {
  CO_ASSIGN_OR_RETURN(int changed, co_await Step());
  change.changed = true;
  // Where a cancellation would show, if it reached this.
  if (co_await IsCancelled()) co_return absl::CancelledError();
  change.recorded = true;
  co_return changed;
}
Co<Number> LookThenChange(Change &change) {
  CO_RETURN_IF_ERROR((co_await Step()).status());
  co_return co_await Shielded(ChangeAndRecord(change));
}

// When the request is cancelled. Not all of these come up in each proof.
enum class Cancelled { kBeforeStart, kAtFirst, kAtSecond, kNever };

void ProveShielded(Cancelled when) {
  TwoAtATime io;
  Change change;
  Request<Number> request(io, LookThenChange(change));
  request.Start();
  EXPECT_TRUE(io.in_flight() == 1);
  if (when == Cancelled::kAtFirst) request.Cancel();
  int look = AnyAnswer("look fails", "look");
  io.FinishWith(0, look);
  // Too late or not, a cancellation does not keep the change from starting.
  EXPECT_TRUE((io.in_flight() == 1) == (look >= 0));
  if (io.in_flight() > 0) {
    if (when == Cancelled::kAtSecond) request.Cancel();
    EXPECT_FALSE(io.cancelled(0));
    io.FinishWith(0, AnyAnswer("change fails", "change"));
  }
  EXPECT_TRUE(io.in_flight() == 0);
  EXPECT_TRUE(request.result().has_value());
  EXPECT_TRUE(change.recorded == change.changed);
  EXPECT_TRUE(request.result()->ok() == change.changed);
  SOMETIMES(!change.changed);
  SOMETIMES(change.changed);
}
PROVED_TEST(ShieldedProof, CancelledAtTheLook) {
  ProveShielded(Cancelled::kAtFirst);
}
PROVED_TEST(ShieldedProof, CancelledAtTheChange) {
  ProveShielded(Cancelled::kAtSecond);
}
PROVED_TEST(ShieldedProof, NeverCancelled) { ProveShielded(Cancelled::kNever); }

// One task that `source` cancels, and then another of the same coroutine. Which
// succeeded: 1 for the one, 2 for the other.
Co<uint32_t> OneThenAnother(CancelSource &source) {
  Number one = co_await Cancellable(source, Step());
  Number other = co_await Step();
  co_return (one.ok() ? 1u : 0u) + (other.ok() ? 2u : 0u);
}

void ProveCancelSource(Cancelled when) {
  TwoAtATime io;
  CancelSource source;
  int one = AnyAnswer("one fails", "one");
  int other = AnyAnswer("other fails", "other");
  Request<uint32_t> request(io, OneThenAnother(source));
  if (when == Cancelled::kBeforeStart) source.Cancel();
  request.Start();
  if (when == Cancelled::kAtFirst) {
    EXPECT_FALSE(io.cancelled(0));
    source.Cancel();
    EXPECT_TRUE(io.cancelled(0));
    io.FinishWith(0, one);
  }
  // The other one is started, and nobody cancels it.
  EXPECT_TRUE(io.in_flight() == 1);
  EXPECT_FALSE(io.cancelled(0));
  io.FinishWith(0, other);
  uint32_t want = (when == Cancelled::kAtFirst && one >= 0 ? 1u : 0u) +
                  (other >= 0 ? 2u : 0u);
  EXPECT_TRUE(request.result() == want);
  SOMETIMES(want == 0);
  SOMETIMES(want >= 2);
}
PROVED_TEST(CancelSourceProof, CancelledBeforeStart) {
  ProveCancelSource(Cancelled::kBeforeStart);
}
PROVED_TEST(CancelSourceProof, CancelledInFlight) {
  ProveCancelSource(Cancelled::kAtFirst);
}

// What the two gave: a value, or -errno.
int AsAnswer(const Number &number) {
  return number.ok() ? *number : -bedrock::StatusToErrno(number.status());
}
Co<std::array<int, 2>> Both() {
  const auto [first, second] = co_await WhenAll(Step(), Step());
  co_return std::array<int, 2>{AsAnswer(first), AsAnswer(second)};
}

// The task `ends_first`, 0 or 1, has its answer before the other.
void ProveBoth(size_t ends_first, Cancelled when) {
  TwoAtATime io;
  int early = AnyAnswer("early fails", "early");
  int late = AnyAnswer("late fails", "late");
  Request<std::array<int, 2>> request(io, Both());
  request.Start();
  EXPECT_TRUE(io.in_flight() == 2);
  if (when == Cancelled::kAtFirst) {
    request.Cancel();
    EXPECT_TRUE(io.cancelled(0) && io.cancelled(1));
  }
  io.FinishWith(ends_first, early);
  // It waits for the other one, however the first ended.
  EXPECT_FALSE(request.result().has_value());
  bool other_cancelled = early < 0 || when == Cancelled::kAtFirst;
  EXPECT_TRUE(io.cancelled(0) == other_cancelled);
  io.FinishWith(0, late);
  EXPECT_TRUE(request.result().has_value());
  if (!request.result().has_value()) return;
  EXPECT_TRUE(request.result()->at(ends_first) == early);
  EXPECT_TRUE(request.result()->at(1 - ends_first) == late);
  SOMETIMES(early < 0 && late < 0);
  SOMETIMES(early >= 0 && late >= 0);
}
PROVED_TEST(WhenAllProof, FirstEndsFirst) { ProveBoth(0, Cancelled::kNever); }
PROVED_TEST(WhenAllProof, SecondEndsFirst) { ProveBoth(1, Cancelled::kNever); }
PROVED_TEST(WhenAllProof, FirstEndsFirstCancelled) {
  ProveBoth(0, Cancelled::kAtFirst);
}
PROVED_TEST(WhenAllProof, SecondEndsFirstCancelled) {
  ProveBoth(1, Cancelled::kAtFirst);
}

// Two values for each answer, as getdents64 gives several entries at a time.
Generator<int> Listing() {
  int at = 0;
  for (int i = 0; i < 2; ++i) {
    CO_RETURN_IF_ERROR((co_await Step()).status());
    co_yield at++;
    co_yield at++;
  }
  co_return absl::OkStatus();
}
// How many there were, or -1 less that for an error after them.
Co<int> CountListing() {
  Generator<int> numbers = Listing();
  int next = 0;
  while (const int *number = co_await numbers.Next()) {
    EXPECT_TRUE(*number == next);
    ++next;
  }
  co_return numbers.status().ok() ? next : -1 - next;
}
PROVED_TEST(GeneratorProof, GivesWhatCameBeforeAnError) {
  TwoAtATime io;
  int first = AnyAnswer("first fails", "first");
  int second = AnyAnswer("second fails", "second");
  Request<int> request(io, CountListing());
  request.Start();
  io.FinishWith(0, first);
  EXPECT_TRUE(io.in_flight() == (first < 0 ? 0 : 1));
  if (io.in_flight() > 0) io.FinishWith(0, second);
  constexpr int kAll = 4;
  constexpr int kFirstTwo = -3;
  int want = kAll;
  if (second < 0) want = kFirstTwo;
  if (first < 0) want = -1;
  EXPECT_TRUE(request.result() == want);
  SOMETIMES(want == kAll);
  SOMETIMES(want == kFirstTwo);
}

Co<uint32_t> One() { co_return 1; }
Co<uint32_t> CountOnes(uint32_t times) {
  uint32_t count = 0;
  while (count < times) count += co_await One();
  co_return count;
}
// The same one handover later.
Co<uint32_t> CountOnesLater(uint32_t times) {
  co_return co_await CountOnes(times);
}
// A loop has the thread for one turn, and goes on where it was. The lengths are
// those around a turn: with all the shorter ones too, crux took over 3 minutes.
// co_test has loops without end.
PROVED_TEST(TurnsProof, ALoopEndsInItsTurnOrGoesOnInTheNext) {
  // One to the task and one back.
  constexpr uint32_t kHandoversEach = 2;
  constexpr uint32_t kInATurn = Turns::kHandovers / kHandoversEach;
  constexpr uint32_t kAround = 2;
  uint32_t times = kInATurn + kAround - Any32UpTo("fewer", 2 * kAround);
  TwoAtATime io;
  // The last handover of the turn is then to the task, and the one back is not
  // put off.
  Request<uint32_t> request(
      io, Either("later") ? CountOnesLater(times) : CountOnes(times));
  request.Start();
  bool ended = times <= kInATurn;
  EXPECT_TRUE(request.result().has_value() == ended);
  EXPECT_TRUE(io.turns().any_put_off() == !ended);
  if (!ended) io.turns().RunPutOff();
  EXPECT_TRUE(request.result() == times);
  EXPECT_FALSE(io.turns().any_put_off());
  SOMETIMES(ended);
  SOMETIMES(!ended);
}

// How far a request has come.
struct Progress {
  bool gave = false;
  bool went_on = false;
};
Co<int> Give(Progress &progress) {
  progress.gave = true;
  co_return 0;
}
Generator<int> GiveValue(Progress &progress) {
  progress.gave = true;
  co_yield 0;
  co_return absl::OkStatus();
}
Co<uint32_t> GoOnAfter(uint32_t times, bool yields, Progress &progress) {
  Generator<int> values = GiveValue(progress);
  uint32_t count = 0;
  while (count < times) count += co_await One();
  if (yields) {
    (void)co_await values.Next();
  } else {
    (void)co_await Give(progress);
  }
  progress.went_on = true;
  co_return count;
}
// The same one handover later, as each One takes two.
Co<uint32_t> GoOnLater(uint32_t times, bool yields, Progress &progress) {
  co_return co_await GoOnAfter(times, yields, progress);
}
// Wherever in a turn it is, no other request runs between a co_return or
// co_yield and what follows the co_await for it.
PROVED_TEST(TurnsProof, NothingRunsBetweenAnAnswerAndTheWaiter) {
  constexpr uint32_t kAround = 2;
  uint32_t times =
      (Turns::kHandovers / 2) + 1 - Any32UpTo("fewer", 2 * kAround);
  bool yields = Either("yields");
  TwoAtATime io;
  Progress progress;
  Request<uint32_t> request(io, Either("later")
                                    ? GoOnLater(times, yields, progress)
                                    : GoOnAfter(times, yields, progress));
  request.Start();
  EXPECT_TRUE(progress.went_on == progress.gave);
  SOMETIMES(progress.gave && yields);
  SOMETIMES(progress.gave && !yields);
  SOMETIMES(!progress.gave);
  if (io.turns().any_put_off()) io.turns().RunPutOff();
  EXPECT_TRUE(progress.went_on);
}

}  // namespace
}  // namespace co

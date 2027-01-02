// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Mutex among three that want it: one at a time has it, the next one is the one
// that asked first and still waits, and nobody's cancellation loses it. And
// MutexLock, which has it over a wait. And one that is cancelled before it asks
// does not get it.
//
// Not covered: more than three, as each only looks at the head of the queue or
// at itself; and other threads, whose steps the absl::Mutex puts in a row.
#include "ringwork/mutex.h"

#include <cerrno>
#include <optional>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/status.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/event.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"
#include "ringwork/status_macros.h"

namespace co {
namespace {

using ::bedrock::Either;

// A Mutex waits by its Events alone, which answer in the inbox.
class InboxIo final : public Io {
 public:
  std::optional<int> Submit(Operation & /*operation*/) override {
    __builtin_trap();
  }
  void Cancel(Operation & /*operation*/) override { __builtin_trap(); }
  Inbox &inbox() override { return inbox_; }

 private:
  Inbox inbox_{[] {}};
};

// A request for the lock, which holds it as long as this lives.
class Wanted {
 public:
  Wanted(Io &io, Mutex &mutex) : request_(io, mutex.Lock()) {
    request_.Start();
  }
  void Cancel() { request_.Cancel(); }
  bool is_over() { return request_.result().has_value(); }
  bool has_it() {
    const std::optional<absl::StatusOr<Mutex::Held>> &result =
        request_.result();
    return result.has_value() && result->ok();
  }

 private:
  Request<absl::StatusOr<Mutex::Held>> request_;
};

bool Has(std::optional<Wanted> &wanted) {
  return wanted.has_value() && wanted->has_it();
}

PROVED_TEST(MutexTest, OneAtATimeHasItInTheOrderInWhichTheyAsked) {
  InboxIo io;
  Mutex mutex;
  std::optional<Wanted> first(std::in_place, io, mutex);
  std::optional<Wanted> second(std::in_place, io, mutex);
  std::optional<Wanted> third(std::in_place, io, mutex);
  EXPECT_TRUE(Has(first) && !Has(second) && !Has(third));

  // Cancelled before the first one gives it back, or just after that.
  bool cancel_second = Either("cancel the second");
  bool cancel_third = Either("cancel the third");
  bool before = Either("before the first one is done");
  bool runs_between = Either("they notice before the first one is done");
  if (before && cancel_second) second->Cancel();
  if (before && cancel_third) third->Cancel();
  if (runs_between) io.inbox().FinishAnswered();
  first.reset();
  if (!before && cancel_second) second->Cancel();
  if (!before && cancel_third) third->Cancel();
  // The second one may have to hand it on.
  io.inbox().FinishAnswered();
  io.inbox().FinishAnswered();

  EXPECT_TRUE(second->is_over());
  EXPECT_TRUE(!(Has(second) && Has(third)));
  EXPECT_TRUE(Has(second) == !(before && cancel_second));
  EXPECT_TRUE(Has(second) || cancel_third || Has(third));
  SOMETIMES(Has(second) && cancel_second);
  SOMETIMES(Has(third));

  if (!second->is_over()) {
    // A mistake, whose proof has to end well all the same.
    third.reset();
    io.inbox().FinishAnswered();
    return;
  }
  second.reset();
  io.inbox().FinishAnswered();
  EXPECT_TRUE(third->is_over());
  EXPECT_TRUE(Has(third) || cancel_third);
  third.reset();
  std::optional<Wanted> last(std::in_place, io, mutex);
  EXPECT_TRUE(Has(last));
}

PROVED_TEST(MutexTest, OneThatIsCancelledAlreadyDoesNotGetIt) {
  InboxIo io;
  Mutex mutex;
  bool held = Either("another one has it");
  SOMETIMES(held);
  std::optional<Wanted> holder;
  if (held) holder.emplace(io, mutex);
  Request<absl::StatusOr<Mutex::Held>> late(io, mutex.Lock());
  late.Cancel();
  late.Start();
  io.inbox().FinishAnswered();
  const std::optional<absl::StatusOr<Mutex::Held>> &result = late.result();
  EXPECT_TRUE(result.has_value());
  if (!result.has_value()) return;
  EXPECT_TRUE(bedrock::StatusToErrno(result->status()) == ECANCELED);
}

Co<absl::Status> HoldsUntil(Mutex &mutex, Event &event, bool &got_it) {
  MutexLock lock(mutex);
  CO_RETURN_IF_ERROR(co_await lock.Lock());
  got_it = true;
  co_return co_await event.Wait();
}

PROVED_TEST(MutexTest, AMutexLockHasItOverAWaitUntilItGoes) {
  InboxIo io;
  Mutex mutex;
  std::optional<Wanted> before(std::in_place, io, mutex);
  Event event;
  bool got_it = false;
  Request<absl::Status> holder(io, HoldsUntil(mutex, event, got_it));
  holder.Start();
  std::optional<Wanted> after(std::in_place, io, mutex);
  bool cancelled = Either("cancelled while it waits for the lock");
  SOMETIMES(cancelled);
  if (cancelled) holder.Cancel();
  io.inbox().FinishAnswered();

  before.reset();
  io.inbox().FinishAnswered();
  // Had the holder let go at once, `after` would have it now.
  io.inbox().FinishAnswered();
  EXPECT_TRUE(holder.result().has_value() == cancelled);
  EXPECT_TRUE(got_it == !cancelled);
  EXPECT_TRUE(Has(after) == cancelled);

  event.Set();
  io.inbox().FinishAnswered();
  io.inbox().FinishAnswered();
  EXPECT_TRUE(holder.result().has_value());
  EXPECT_TRUE(Has(after));
}

}  // namespace
}  // namespace co

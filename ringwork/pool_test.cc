// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// No proof, and none tried: crux runs one thread, and has no kernel.
#include "ringwork/pool.h"

#include <poll.h>
#include <sched.h>
#include <sys/types.h>

#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <deque>
#include <memory>
#include <utility>
#include <vector>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/notification.h"
#include "bedrock/blocking_pool.h"
#include "bedrock/cpu_set.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/thread.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"
#include "ringwork/turns.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::AnyOf;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::Ne;

using Number = absl::StatusOr<int>;

// A thread's Io, woken through an eventfd(2) as a ring's thread is.
class Woken {
 public:
  Woken(bedrock::BlockingPool &pool, bedrock::FileDescriptor answered)
      : answered_(std::move(answered)),
        inbox_([this] {
          EXPECT_THAT(bedrock::syscalls::eventfd_write(answered_, 1), IsOk());
        }),
        io_(pool, inbox_) {}

  PoolIo &io() { return io_; }

  // Waits for a wake, and finishes what is answered.
  // It does not wait while a coroutine is put off.
  void FinishSome() {
    if (io_.turns().any_put_off()) {
      io_.turns().RunPutOff();
      return;
    }
    EXPECT_THAT(bedrock::syscalls::poll(answered_, POLLIN, /*timeout_ms=*/-1),
                IsOkAndHolds(POLLIN));
    EXPECT_THAT(bedrock::syscalls::eventfd_read(answered_),
                IsOkAndHolds(Ge(uint64_t{1})));
    inbox_.FinishAnswered();
  }

  template <typename T>
  T Wait(Request<T> &request) {
    while (!request.result().has_value()) FinishSome();
    return *std::move(request.result());
  }

 private:
  bedrock::FileDescriptor answered_;
  Inbox inbox_;
  PoolIo io_;
};

int ErrnoOf(const Number &number) {
  return bedrock::StatusToErrno(number.status());
}

class PoolTest : public ::testing::Test {
 protected:
  static std::unique_ptr<bedrock::BlockingPool> Pool() {
    absl::StatusOr<std::unique_ptr<bedrock::BlockingPool>> pool =
        bedrock::BlockingPool::Create("pool");
    EXPECT_THAT(pool, IsOk());
    return *std::move(pool);
  }
  static bedrock::FileDescriptor Event() {
    absl::StatusOr<bedrock::FileDescriptor> event =
        bedrock::syscalls::eventfd(0);
    EXPECT_THAT(event, IsOk());
    return *std::move(event);
  }
};

struct Threads {
  pid_t called = 0;
  pid_t finished = 0;
};
Co<Number> WhereItRuns(Threads &threads) {
  Number answer = co_await Blocking([&] {
    threads.called = bedrock::syscalls::gettid();
    return 7;
  });
  threads.finished = bedrock::syscalls::gettid();
  co_return answer;
}

TEST_F(PoolTest, CallsOnItsOwnThreadAndFinishesOnTheCallers) {
  std::unique_ptr<bedrock::BlockingPool> pool = Pool();
  Woken woken(*pool, Event());
  Threads threads;
  Request<Number> request(woken.io(), WhereItRuns(threads));
  request.Start();
  EXPECT_THAT(woken.Wait(request), IsOkAndHolds(7));
  EXPECT_THAT(threads.called, Ne(bedrock::syscalls::gettid()));
  EXPECT_THAT(threads.finished, Eq(bedrock::syscalls::gettid()));
}

// A request's `call` is a variable: the request outlives the expression that
// makes it.
Co<Number> Call(absl::FunctionRef<int()> call) {
  co_return co_await Blocking(call);
}

// Whether `thread` may run on the CPU of this one alone.
bool IsBoundHere(pid_t thread) {
  absl::StatusOr<cpu_set_t> found =
      bedrock::syscalls::sched_getaffinity(thread);
  cpu_set_t here = bedrock::CpuSetOf(bedrock::syscalls::sched_getcpu());
  return found.ok() && std::bit_cast<bedrock::CpuSetWords>(*found) ==
                           std::bit_cast<bedrock::CpuSetWords>(here);
}

// The pool binds the thread that made a call to the CPU of who submitted it
// near. That can take a moment, so the thread before the last is looked at too.
TEST_F(PoolTest, CallsAreMadeNearTheThreadThatWaitsForThem) {
  constexpr int kMostCalls = 100000;
  std::unique_ptr<bedrock::BlockingPool> pool = Pool();
  Woken woken(*pool, Event());
  std::atomic<bool> bound = false;
  auto call = [&] {
    pid_t before = 0;
    pid_t last = 0;
    for (int i = 0; i < kMostCalls && !bound.load(); ++i) {
      Threads threads;
      Request<Number> request(woken.io(), WhereItRuns(threads));
      request.Start();
      EXPECT_THAT(woken.Wait(request), IsOkAndHolds(7));
      before = std::exchange(last, threads.called);
      bound.store(IsBoundHere(last) || (before != 0 && IsBoundHere(before)));
    }
  };
  {
    ASSERT_OK_AND_ASSIGN(
        bedrock::Thread caller,
        bedrock::Thread::Start(
            {.name = "caller",
             .affinity = bedrock::CpuSetOf(bedrock::syscalls::sched_getcpu())},
            call));
  }
  EXPECT_TRUE(bound.load());
}

TEST_F(PoolTest, GivesTheErrnoOfTheCall) {
  std::unique_ptr<bedrock::BlockingPool> pool = Pool();
  Woken woken(*pool, Event());
  auto fail = [] { return -ENOENT; };
  Request<Number> request(woken.io(), Call(fail));
  request.Start();
  EXPECT_THAT(ErrnoOf(woken.Wait(request)), Eq(ENOENT));
}

Co<int> CountRefused(int calls) {
  int refused = 0;
  for (int i = 0; i < calls; ++i) {
    Number answer = co_await Blocking([] { return 0; });
    refused += answer.ok() ? 0 : 1;
  }
  co_return refused;
}

// No answer of the pool wakes the thread for it.
TEST_F(PoolTest, ARequestThatIsPutOffGoesOn) {
  std::unique_ptr<bedrock::BlockingPool> pool = Pool();
  Woken woken(*pool, Event());
  constexpr int kCalls = 2 * Turns::kHandovers;
  Request<int> request(woken.io(), CountRefused(kCalls));
  request.Cancel();
  request.Start();
  EXPECT_THAT(woken.Wait(request), Eq(kCalls));
}

// A request for one call. What is made in place, as here, need not move.
struct CallRequest {
  CallRequest(Io &io, absl::FunctionRef<int()> call) : request(io, Call(call)) {
    request.Start();
  }
  Request<Number> request;
};

// As an unlock lets go on those that wait for the lock.
TEST_F(PoolTest, CallsWaitForOneThatIsSubmittedAfterThem) {
  constexpr int kWaiters = 16;
  std::unique_ptr<bedrock::BlockingPool> pool = Pool();
  Woken woken(*pool, Event());
  absl::Notification unlocked;
  auto wait = [&] {
    unlocked.WaitForNotification();
    return 0;
  };
  auto unlock = [&] {
    unlocked.Notify();
    return 0;
  };
  std::deque<CallRequest> requests;
  for (int i = 0; i < kWaiters; ++i) {
    requests.emplace_back(woken.io(), wait);
  }
  requests.emplace_back(woken.io(), unlock);
  for (CallRequest &each : requests) {
    EXPECT_THAT(woken.Wait(each.request), IsOkAndHolds(0));
  }
}

TEST_F(PoolTest, ACancelledCallThatHasBegunRunsToItsEnd) {
  std::unique_ptr<bedrock::BlockingPool> pool = Pool();
  Woken woken(*pool, Event());
  absl::Notification begun;
  absl::Notification go_on;
  auto call = [&] {
    begun.Notify();
    go_on.WaitForNotification();
    return 7;
  };
  Request<Number> request(woken.io(), Call(call));
  request.Start();
  begun.WaitForNotification();
  request.Cancel();
  go_on.Notify();
  EXPECT_THAT(woken.Wait(request), IsOkAndHolds(7));
}

Co<int> AddUp(int calls) {
  int sum = 0;
  for (int i = 0; i < calls; ++i) {
    auto [a, b] =
        co_await WhenAll(Call([&] { return i; }), Call([&] { return 1; }));
    if (!a.ok() || !b.ok()) co_return -1;
    sum += *a + *b;
  }
  co_return sum;
}

// What tsan is to look at: several threads with an Io each, on one pool, with
// calls that end in any order and requests that are cancelled at any point.
TEST_F(PoolTest, ServesManyThreadsAtOnce) {
  constexpr int kCalls = 200;
  constexpr int kIos = 4;
  std::unique_ptr<bedrock::BlockingPool> pool = Pool();
  auto serve = [&pool] {
    Woken woken(*pool, Event());
    for (int i = 0; i < kCalls; ++i) {
      Request<int> cancelled(woken.io(), AddUp(2));
      cancelled.Start();
      cancelled.Cancel();
      // 0 + 1 + 1 + 1 when nothing was cancelled in time.
      EXPECT_THAT(woken.Wait(cancelled), AnyOf(-1, 3));
    }
    Request<int> request(woken.io(), AddUp(kCalls));
    request.Start();
    EXPECT_THAT(woken.Wait(request), Eq(kCalls * (kCalls - 1) / 2 + kCalls));
  };
  std::vector<bedrock::Thread> threads;
  for (int i = 0; i < kIos; ++i) {
    ASSERT_OK_AND_ASSIGN(bedrock::Thread thread,
                         bedrock::Thread::Start({.name = "io"}, serve));
    threads.push_back(std::move(thread));
  }
}

}  // namespace
}  // namespace co

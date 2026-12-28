// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/pool.h"

#include <poll.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/barrier.h"
#include "absl/synchronization/notification.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/testonly/case_name.h"
#include "bedrock/thread.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AnyOf;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::Ne;

using Number = absl::StatusOr<int>;

// A thread's Io, woken through an eventfd(2) as a ring's thread is.
class Woken {
 public:
  Woken(ThreadPool &pool, bedrock::FileDescriptor answered)
      : answered_(std::move(answered)),
        inbox_([this] {
          EXPECT_THAT(bedrock::syscalls::eventfd_write(answered_, 1), IsOk());
        }),
        io_(pool, inbox_) {}

  PoolIo &io() { return io_; }

  // Waits for a wake, and finishes what is answered.
  void FinishSome() {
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
  static std::unique_ptr<ThreadPool> Pool(size_t threads) {
    absl::StatusOr<std::unique_ptr<ThreadPool>> pool =
        ThreadPool::Create({.name = "pool", .threads = threads});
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
  std::unique_ptr<ThreadPool> pool = Pool(1);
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

TEST_F(PoolTest, GivesTheErrnoOfTheCall) {
  std::unique_ptr<ThreadPool> pool = Pool(1);
  Woken woken(*pool, Event());
  auto fail = [] { return -ENOENT; };
  Request<Number> request(woken.io(), Call(fail));
  request.Start();
  EXPECT_THAT(ErrnoOf(woken.Wait(request)), Eq(ENOENT));
}

TEST_F(PoolTest, RunsAsManyCallsAtOnceAsItHasThreads) {
  constexpr int kThreads = 3;
  std::unique_ptr<ThreadPool> pool = Pool(kThreads);
  Woken woken(*pool, Event());
  // Each call waits for the others to have begun.
  absl::Barrier begun(kThreads);
  auto meet = [&] {
    begun.Block();
    return 0;
  };
  auto all = [&]() -> Co<bool> {
    auto [a, b, c] = co_await WhenAll(Call(meet), Call(meet), Call(meet));
    co_return a.ok() && b.ok() && c.ok();
  };
  Request<bool> request(woken.io(), all());
  request.Start();
  EXPECT_TRUE(woken.Wait(request));
}

TEST_F(PoolTest, EachThreadHasAUmaskOfItsOwn) {
  std::unique_ptr<ThreadPool> pool = Pool(2);
  Woken woken(*pool, Event());
  mode_t ours = bedrock::syscalls::umask(S_IWOTH);
  absl::Notification changed;
  absl::Notification read;
  auto change = [&] {
    bedrock::syscalls::umask(S_IRWXO);
    changed.Notify();
    read.WaitForNotification();
    return 0;
  };
  // On the other thread, for the first is in `change`.
  auto look = [&] {
    changed.WaitForNotification();
    mode_t found = bedrock::syscalls::umask(0);
    read.Notify();
    return static_cast<int>(found);
  };
  auto both = [&]() -> Co<Number> {
    auto [first, second] = co_await WhenAll(Call(change), Call(look));
    co_return second;
  };
  Request<Number> request(woken.io(), both());
  request.Start();
  Number other = woken.Wait(request);
  mode_t here = bedrock::syscalls::umask(ours);
  EXPECT_THAT(here, Eq(S_IWOTH));
  // The pool's threads began with the umask of the test's start.
  EXPECT_THAT(other, IsOkAndHolds(static_cast<int>(ours)));
}

// How often a call ran.
class Count {
 public:
  int Add() { return ++count_; }
  int count() const { return count_; }

 private:
  int count_ = 0;
};

TEST_F(PoolTest, ACancelledCallThatHasNotBegunNeverRuns) {
  std::unique_ptr<ThreadPool> pool = Pool(1);
  Woken woken(*pool, Event());
  absl::Notification go_on;
  auto wait = [&] {
    go_on.WaitForNotification();
    return 1;
  };
  Request<Number> first(woken.io(), Call(wait));
  Count ran;
  auto count = [&] { return ran.Add(); };
  Request<Number> second(woken.io(), Call(count));
  first.Start();
  second.Start();
  second.Cancel();
  // Not inside Cancel.
  EXPECT_THAT(second.result(), Eq(std::nullopt));
  // The only thread is still in the first call.
  EXPECT_THAT(ErrnoOf(woken.Wait(second)), Eq(ECANCELED));
  go_on.Notify();
  EXPECT_THAT(woken.Wait(first), IsOkAndHolds(1));
  EXPECT_THAT(ran.count(), Eq(0));
}

TEST_F(PoolTest, ACancelledCallThatHasBegunRunsToItsEnd) {
  std::unique_ptr<ThreadPool> pool = Pool(1);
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
  std::unique_ptr<ThreadPool> pool = Pool(3);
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

struct RefusedOptions {
  std::string_view name;
  std::string thread_name;
  size_t threads;
};

class ThreadPoolOptionsTest : public testing::TestWithParam<RefusedOptions> {};

// NOLINTNEXTLINE(misc-override-with-different-visibility): gtest macro code
TEST_P(ThreadPoolOptionsTest, AreRefused) {
  EXPECT_THAT(ThreadPool::Create({.name = GetParam().thread_name,
                                  .threads = GetParam().threads}),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

// NOLINTNEXTLINE(modernize-type-traits): gtest macro expansion.
INSTANTIATE_TEST_SUITE_P(
    Cases, ThreadPoolOptionsTest,
    testing::Values(RefusedOptions{"RefusesToBeWithoutThreads", "none", 0},
                    RefusedOptions{"AThreadThatCannotStartIsAnError",
                                   "a name that is too long", 2}),
    bedrock::CaseName());

}  // namespace
}  // namespace co

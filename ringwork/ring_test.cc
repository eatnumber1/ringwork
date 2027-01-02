// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/ring.h"

#include <fcntl.h>
#include <liburing.h>
#include <liburing/io_uring.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/functional/any_invocable.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/proc_file.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/io.h"
#include "ringwork/syscalls.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::AllOf;
using ::testing::Each;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::FieldsAre;
using ::testing::Gt;
using ::testing::HasSubstr;
using ::testing::Lt;
using ::testing::Not;
using ::testing::Optional;

using Number = absl::StatusOr<int>;

// The call is never what a ring's kernel has to fall back on, so it answers
// what no read does.
constexpr int kCalled = -EXDEV;

Co<Number> Read(int fd, char &byte) {
  co_return co_await OnRing(
      "read",
      [&](RingEntry &entry) {
        io_uring_prep_read(&entry.sqe, fd, &byte, 1, 0);
      },
      [] { return kCalled; });
}

constexpr std::byte kAllBits{0xff};

// A command that fills its room in the entry.
Co<Number> Command(const bedrock::FileDescriptor &device) {
  co_return co_await OnRing(
      "command",
      [&](RingEntry &entry) {
        io_uring_prep_rw(IORING_OP_URING_CMD, &entry.sqe, -1, nullptr, 0, 0);
        entry.SetFd(device);
        std::ranges::fill(entry.command(), kAllBits);
      },
      [] { return -EOPNOTSUPP; });
}

// What an entry of a ring calls it.
int NumberOf(const bedrock::FileDescriptor &fd) {
  RingEntry entry = {};
  entry.SetFd(fd);
  return entry.sqe.fd;
}

int ErrnoOf(const Number &number) {
  return bedrock::StatusToErrno(number.status());
}

class RingTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_THAT(pipe2(pipe_.data(), O_CLOEXEC), Eq(0));
    MakeRing(8);
  }
  ~RingTest() override {
    for (const int fd : pipe_) close(fd);
  }

  void MakeRing(unsigned entries) {
    absl::StatusOr<bedrock::FileDescriptor> wake =
        bedrock::syscalls::eventfd(0);
    ASSERT_THAT(wake, IsOk());
    wake_ = *std::move(wake);
    absl::StatusOr<std::unique_ptr<Ring>> ring =
        Ring::Create(entries, blocking_, wake_, [this] { ++wakes_; });
    ASSERT_THAT(ring, IsOk());
    ring_ = *std::move(ring);
  }

  void Write(std::string_view text) {
    ASSERT_THAT(write(pipe_[1], text.data(), text.size()),
                Eq(static_cast<ssize_t>(text.size())));
  }

  template <typename T>
  void RunToEnd(Request<T> &request) {
    while (!request.result().has_value()) ASSERT_THAT(ring_->RunOnce(), IsOk());
  }

  std::array<int, 2> pipe_ = {-1, -1};
  FakeIo blocking_;
  bedrock::FileDescriptor wake_;
  int wakes_ = 0;
  std::unique_ptr<Ring> ring_;
};

TEST_F(RingTest, AWriteOfAnotherThreadWakesIt) {
  for (const int wakes : {1, 2}) {
    std::thread([this] {
      EXPECT_THAT(bedrock::syscalls::eventfd_write(wake_, 1), IsOk());
    }).join();
    ASSERT_THAT(ring_->RunOnce(), IsOk());
    EXPECT_THAT(wakes_, Eq(wakes));
  }
}

Co<int> Nothing() { co_return 0; }
Co<int> CountTo(int end) {
  int count = 0;
  while (count < end) count += 1 + co_await Nothing();
  co_return count;
}

TEST_F(RingTest, DoesNotSleepWhileACoroutineCanGoOn) {
  // Many turns, and nothing else that would wake the ring.
  constexpr int kMany = 10'000;
  Request<int> request(*ring_, CountTo(kMany));
  request.Start();
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(kMany));
}

Co<Number> ReadAndTell(int fd, char &byte, bool &done) {
  Number read = co_await Read(fd, byte);
  done = true;
  co_return read;
}
Co<int> RunUntil(const bool &done) {
  int sum = 0;
  while (!done) sum += co_await Nothing();
  co_return sum;
}

TEST_F(RingTest, OthersGetTheirTurnBesideOneThatNeverWaits) {
  char byte = 0;
  bool done = false;
  Request<Number> read(*ring_, ReadAndTell(pipe_[0], byte, done));
  Request<int> busy(*ring_, RunUntil(done));
  read.Start();
  Write("x");
  busy.Start();
  RunToEnd(busy);
  EXPECT_THAT(read.result(), Optional(IsOkAndHolds(1)));
}

TEST_F(RingTest, ReadsWhatArrivesLater) {
  char byte = 0;
  Request<Number> request(*ring_, Read(pipe_[0], byte));
  request.Start();
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  Write("x");
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(1)));
  EXPECT_THAT(byte, Eq('x'));
}

TEST_F(RingTest, GivesTheErrnoOfTheKernel) {
  char byte = 0;
  Request<Number> request(*ring_, Read(-1, byte));
  request.Start();
  RunToEnd(request);
  EXPECT_THAT(ErrnoOf(*request.result()), Eq(EBADF));
}

TEST_F(RingTest, CancelsAReadThatWouldWaitForever) {
  char byte = 0;
  char other = 0;
  Request<Number> request(*ring_, Read(pipe_[0], byte));
  request.Start();
  // The first is in the kernel when it is cancelled.
  Request<Number> bad(*ring_, Read(-1, other));
  bad.Start();
  RunToEnd(bad);
  ASSERT_THAT(request.result(), Eq(std::nullopt));
  request.Cancel();
  RunToEnd(request);
  EXPECT_THAT(ErrnoOf(*request.result()), Eq(ECANCELED));
}

// Every read waits, so all three cancellations find the ring full.
TEST_F(RingTest, StartsAndCancelsMoreThanTheRingHasRoomFor) {
  MakeRing(1);
  std::array<char, 3> bytes = {};
  auto all = [&]() -> Co<std::tuple<Number, Number, Number>> {
    co_return co_await WhenAll(Read(pipe_[0], bytes[0]),
                               Read(pipe_[0], bytes[1]),
                               Read(pipe_[0], bytes[2]));
  };
  Request<std::tuple<Number, Number, Number>> request(*ring_, all());
  request.Start();
  request.Cancel();
  RunToEnd(request);
  const auto &[first, second, third] = *request.result();
  EXPECT_THAT(ErrnoOf(first), Eq(ECANCELED));
  EXPECT_THAT(ErrnoOf(second), Eq(ECANCELED));
  EXPECT_THAT(ErrnoOf(third), Eq(ECANCELED));
}

Co<Number> ReadThen(int fd, char &byte, absl::FunctionRef<void()> then) {
  Number read = co_await Read(fd, byte);
  then();
  co_return read;
}

// The answer is there when the cancellation finds the ring full. What is left
// of it would be read after its end, which the address sanitizer reports. No
// proof tried: crux has no kernel to answer the ring.
TEST_F(RingTest, ForgetsACancellationThatCameTooLate) {
  MakeRing(1);
  char byte = 0;
  Request<Number> blocks(*ring_, Read(pipe_[0], byte));
  {
    Request<Number> late(*ring_, Read(pipe_[0], byte));
    auto fill_and_cancel = [&] {
      blocks.Start();
      late.Cancel();
    };
    Request<Number> first(*ring_, ReadThen(-1, byte, fill_and_cancel));
    first.Start();
    late.Start();
    Write("x");
    ASSERT_THAT(ring_->RunOnce(), IsOk());
    ASSERT_TRUE(first.result().has_value());
    EXPECT_THAT(late.result(), Optional(IsOkAndHolds(1)));
  }
  blocks.Cancel();
  RunToEnd(blocks);
  EXPECT_THAT(blocks.result(), Optional(Not(IsOk())));
}

// An answer from another thread must reach a ring that operations fill. No proof
// tried: crux has no kernel to answer the ring.
TEST_F(RingTest, AWriteWakesItThoughOperationsFillTheRing) {
  MakeRing(1);
  char byte = 0;
  Request<Number> blocks(*ring_, Read(pipe_[0], byte));
  blocks.Start();
  ASSERT_THAT(bedrock::syscalls::eventfd_write(wake_, 1), IsOk());
  ASSERT_THAT(ring_->RunOnce(), IsOk());
  EXPECT_THAT(wakes_, Eq(1));
  Write("x");
  RunToEnd(blocks);
}

TEST_F(RingTest, GivesTheOtherIoWhatHasNoEntry) {
  auto call = []() -> Co<Number> {
    co_return co_await Blocking([] { return 7; });
  };
  Request<Number> request(*ring_, call());
  request.Start();
  ASSERT_THAT(blocking_.in_flight(), Eq(1));
  blocking_.Finish(0);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(7)));
}

TEST_F(RingTest, GivesTheOtherIoWhatTheKernelDoesNotKnow) {
  auto call = []() -> Co<Number> {
    co_return co_await OnRing(
        "unknown", [](RingEntry &entry) { entry.sqe.opcode = IORING_OP_LAST; },
        [] { return 7; });
  };
  Request<Number> request(*ring_, call());
  request.Start();
  ASSERT_THAT(blocking_.in_flight(), Eq(1));
  request.Cancel();
  EXPECT_TRUE(blocking_.cancelled(0));
  blocking_.Finish(0);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(7)));
}

// As another library adds one: /dev/null takes any command and answers 0.
TEST_F(RingTest, CarriesACommandOfADriver) {
  absl::StatusOr<bedrock::FileDescriptor> null =
      bedrock::syscalls::openat(bedrock::DirFd::kCwd, "/dev/null", O_RDWR);
  ASSERT_THAT(null, IsOk());
  Request<Number> request(*ring_, Command(*null));
  request.Start();
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(0)));
}

// A read that a function gets, and no coroutine.
class ReadForFunction {
 public:
  ReadForFunction(int fd, std::vector<int> &answers)
      : fd_(fd), answers_(answers) {}
  Operation &operation() { return operation_; }

 private:
  const int fd_;
  std::vector<int> &answers_;
  char byte_ = 0;
  absl::AnyInvocable<void(RingEntry &)> prepare_ = [this](RingEntry &entry) {
    io_uring_prep_read(&entry.sqe, fd_, &byte_, 1, 0);
  };
  absl::AnyInvocable<int()> call_ = [] { return kCalled; };
  absl::AnyInvocable<void(int)> finished_ = [this](int result) {
    answers_.push_back(result);
  };
  FunctionOperation operation_{prepare_, call_, finished_};
};

Co<absl::Status> FinishFunctionsOf(Ring &ring) {
  co_return ring.FinishFunctions();
}

// Within a coroutine: first alone, then beside a wake and another coroutine,
// whose answers are there before, and then with nothing there, when it does not
// wait. RunOnce does the rest, and finishes functions too.
// No proof: none was tried, as it is the kernel that answers.
TEST_F(RingTest, FinishesFunctionsAndLeavesTheRestToRunOnce) {
  auto finish = [this] {
    Request<absl::Status> request(*ring_, FinishFunctionsOf(*ring_));
    request.Start();
    EXPECT_THAT(request.result(), Optional(IsOk()));
  };
  std::vector<int> answers;
  ReadForFunction alone(pipe_[0], answers);
  EXPECT_THAT(ring_->Submit(alone.operation()), Eq(std::nullopt));
  Write("w");
  finish();
  EXPECT_THAT(answers, ElementsAre(1));

  EXPECT_THAT(bedrock::syscalls::eventfd_write(wake_, 1), IsOk());
  char byte = 0;
  Request<Number> before(*ring_, Read(pipe_[0], byte));
  ReadForFunction beside(pipe_[0], answers);
  ReadForFunction later(pipe_[0], answers);
  Write("xy");
  before.Start();
  EXPECT_THAT(ring_->Submit(beside.operation()), Eq(std::nullopt));
  EXPECT_THAT(ring_->Submit(later.operation()), Eq(std::nullopt));
  for (int i = 0; i < 2; ++i) {
    finish();
    EXPECT_THAT(answers, ElementsAre(1, 1));
  }
  EXPECT_THAT(before.result(), Eq(std::nullopt));
  EXPECT_THAT(wakes_, Eq(0));

  RunToEnd(before);
  EXPECT_THAT(before.result(), Optional(IsOkAndHolds(1)));
  EXPECT_THAT(wakes_, Eq(1));
  EXPECT_THAT(answers, ElementsAre(1, 1));
  Write("z");
  while (answers.size() == 2) ASSERT_THAT(ring_->RunOnce(), IsOk());
  EXPECT_THAT(answers, ElementsAre(1, 1, 1));
}

Co<std::tuple<int, int, int>> ErrnosOfThreeBadReads() {
  char byte = 0;
  auto [first, second, third] =
      co_await WhenAll(Read(-1, byte), Read(-1, byte), Read(-1, byte));
  co_return std::tuple(ErrnoOf(first), ErrnoOf(second), ErrnoOf(third));
}

// The ring has room for two answers, and coroutines' fill it, so the function's
// waits in the kernel. What they get is the same, and a cancellation that comes
// while FinishFunctions has kept it for them is too late, with a full ring too.
// No proof: none was tried, as it is the kernel that answers.
TEST_F(RingTest, FinishesAFunctionThoughCoroutinesAnswersFillTheRing) {
  MakeRing(1);
  Request<std::tuple<int, int, int>> before(*ring_, ErrnosOfThreeBadReads());
  before.Start();
  std::vector<int> answers;
  ReadForFunction function(-1, answers);
  EXPECT_THAT(ring_->Submit(function.operation()), Eq(std::nullopt));
  ASSERT_THAT(ring_->FinishFunctions(), IsOk());
  EXPECT_THAT(answers, ElementsAre(-EBADF));
  EXPECT_THAT(before.result(), Eq(std::nullopt));

  ReadForFunction fills(pipe_[0], answers);
  EXPECT_THAT(ring_->Submit(fills.operation()), Eq(std::nullopt));
  before.Cancel();
  ASSERT_THAT(ring_->RunOnce(), IsOk());
  EXPECT_THAT(before.result(), Optional(FieldsAre(EBADF, EBADF, EBADF)));
  Write("x");
  while (answers.size() == 1) ASSERT_THAT(ring_->RunOnce(), IsOk());
  EXPECT_THAT(answers, ElementsAre(-EBADF, 1));
}

// Another file, one that takes no command, has its number by then.
TEST_F(RingTest, CommandsReachTheRegisteredFile) {
  absl::StatusOr<bedrock::FileDescriptor> null =
      bedrock::syscalls::openat(bedrock::DirFd::kCwd, "/dev/null", O_RDWR);
  ASSERT_THAT(null, IsOk());
  ASSERT_THAT(ring_->RegisterFile(*null), IsOk());
  int number = NumberOf(*null);
  *null = bedrock::FileDescriptor();
  absl::StatusOr<bedrock::FileDescriptor> other = bedrock::syscalls::eventfd(0);
  ASSERT_THAT(other, IsOk());
  ASSERT_THAT(NumberOf(*other), Eq(number));
  Request<Number> request(*ring_, Command(*other));
  request.Start();
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(0)));
}

TEST_F(RingTest, CommandsReachAFileThatIsNotTheRegisteredOne) {
  ASSERT_THAT(ring_->RegisterFile(wake_), IsOk());
  absl::StatusOr<bedrock::FileDescriptor> null =
      bedrock::syscalls::openat(bedrock::DirFd::kCwd, "/dev/null", O_RDWR);
  ASSERT_THAT(null, IsOk());
  Request<Number> request(*ring_, Command(*null));
  request.Start();
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(0)));
}

// The kernel refuses a registered directory here.
TEST_F(RingTest, OpensBelowTheRegisteredDirectory) {
  absl::StatusOr<bedrock::FileDescriptor> dev = bedrock::syscalls::openat(
      bedrock::DirFd::kCwd, "/dev", O_RDONLY | O_DIRECTORY);
  ASSERT_THAT(dev, IsOk());
  ASSERT_THAT(ring_->RegisterFile(*dev), IsOk());
  Request<absl::StatusOr<bedrock::FileDescriptor>> request(
      *ring_, syscalls::openat(*dev, "null", O_RDONLY));
  request.Start();
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOk()));
}

TEST_F(RingTest, RegistersOneFile) {
  ASSERT_THAT(ring_->RegisterFile(wake_), IsOk());
  EXPECT_THAT(bedrock::StatusToErrno(ring_->RegisterFile(wake_)), Eq(EBUSY));
}

// A poll that goes on after each answer has two before the coroutine is
// resumed. FinishFunctions takes another, and then the last.
TEST_F(RingTest, FinishesAtTheLastAnswerWithTheFirst) {
  auto poll = [&]() -> Co<Number> {
    co_return co_await OnRing(
        "poll",
        [&](RingEntry &entry) {
          io_uring_prep_poll_multishot(&entry.sqe, pipe_[0], POLLIN);
        },
        [] { return kCalled; });
  };
  Request<Number> request(*ring_, poll());
  request.Start();
  for (int answer = 0; answer < 2; ++answer) {
    Write("x");
    ASSERT_THAT(ring_->RunOnce(), IsOk());
    ASSERT_THAT(request.result(), Eq(std::nullopt));
  }
  Write("x");
  ASSERT_THAT(ring_->FinishFunctions(), IsOk());
  ASSERT_THAT(request.result(), Eq(std::nullopt));
  request.Cancel();
  ASSERT_THAT(ring_->FinishFunctions(), IsOk());
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(Eq(POLLIN))));
}

TEST(RingEntryTest, ACommandFillsTheEntryToItsEnd) {
  RingEntry entry = {};
  std::ranges::fill(entry.command(), kAllBits);
  EXPECT_THAT(entry.rest, Each(Eq(kAllBits)));
  EXPECT_THAT(entry.sqe.cmd[0], Eq(0xff));
  EXPECT_THAT(entry.sqe.splice_fd_in, Eq(0));
}

// A mapping keeps the ring alive, and with it a FUSE connection whose commands
// are on it: after the ring's end, as liburing 2.5 left one of a ring like
// ours, or after a kill of the process, while another task still has its
// memory.
TEST_F(RingTest, LeavesNothingMapped) {
  auto mapped = [] {
    std::ifstream maps("/proc/self/maps");
    return std::string(std::istreambuf_iterator<char>(maps), {});
  };
  EXPECT_THAT(mapped(),
              AllOf(HasSubstr("[stack]"), Not(HasSubstr("[io_uring]"))));
  ring_ = nullptr;
  EXPECT_THAT(mapped(), Not(HasSubstr("[io_uring]")));
}

TEST(RingCreateTest, ItsMemoryGoesWithTheRing) {
  auto pages = []() -> int64_t {
    absl::StatusOr<std::string> sizes =
        bedrock::ReadProcFile("/proc/self/statm");
    if (!sizes.ok()) {
      ADD_FAILURE() << sizes.status();
      return 0;
    }
    int64_t all = 0;
    std::istringstream(*sizes) >> all;
    return all;
  };
  FakeIo blocking;
  absl::StatusOr<bedrock::FileDescriptor> wake = bedrock::syscalls::eventfd(0);
  ASSERT_THAT(wake, IsOk());
  int64_t before = pages();
  ASSERT_THAT(before, Gt(0));
  // chosen: many, so that what else is mapped meanwhile is less than theirs.
  constexpr int kRings = 64;
  for (int i = 0; i < kRings; ++i) {
    ASSERT_THAT(Ring::Create(kRings, blocking, *wake, [] {}), IsOk());
  }
  // Each ring has two pages or more.
  EXPECT_THAT(pages(), Lt(before + kRings));
}

TEST(RingCreateTest, GivesTheErrnoForARingWithoutRoom) {
  FakeIo blocking;
  absl::StatusOr<bedrock::FileDescriptor> wake = bedrock::syscalls::eventfd(0);
  ASSERT_THAT(wake, IsOk());
  EXPECT_THAT(
      bedrock::StatusToErrno(Ring::Create(0, blocking, *wake, [] {}).status()),
      Eq(EINVAL));
}

}  // namespace
}  // namespace co

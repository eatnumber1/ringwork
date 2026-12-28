// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What a PollRing makes of the kernel's answers. A proof has what it does with
// the operations that it holds (ringwork/proof/held_operations_test.cc).
// No proof: none of the rest was tried. It is which descriptors poll(2) waits
// for, and what RWF_NOWAIT does on each kind of file, so a stand-in for the
// kernel would only repeat what this expects.
#include "ringwork/poll_ring.h"

#include <fcntl.h>
#include <liburing.h>
#include <liburing/io_uring.h>
#include <linux/fs.h>
// <csignal> does not promise SIGUSR1.
#include <signal.h>  // NOLINT(modernize-deprecated-headers)
#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/syscalls_process.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "bedrock/thread.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/io.h"
#include "ringwork/syscalls.h"
#include "ringwork/testonly/fake_io.h"
#include "ringwork/turns.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::bedrock::DirFd;
using ::bedrock::FileDescriptor;
using ::testing::Eq;
using ::testing::Lt;
using ::testing::Optional;

using Size = absl::StatusOr<size_t>;
using Number = absl::StatusOr<int>;

Co<Size> Write(const FileDescriptor &fd, std::string_view text) {
  absl::StatusOr<int> wrote = co_await OnRing(
      "write",
      [&](RingEntry &entry) {
        io_uring_prep_write(&entry.sqe, -1, text.data(),
                            static_cast<unsigned>(text.size()),
                            static_cast<uint64_t>(-1));
        entry.SetFd(fd);
      },
      [] { return -EXDEV; });
  co_return wrote;
}

Co<Number> Poll(const FileDescriptor &fd, int16_t events) {
  co_return co_await OnRing(
      "poll",
      [&](RingEntry &entry) {
        io_uring_prep_poll_add(&entry.sqe, -1, static_cast<unsigned>(events));
        entry.SetFd(fd);
      },
      [] { return -EXDEV; });
}

template <typename T>
int ErrnoOf(Request<T> &request) {
  std::optional<T> &result = request.result();
  return result.has_value() ? bedrock::StatusToErrno(result->status()) : 0;
}

class PollRingTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_OK_AND_ASSIGN(wake_, bedrock::syscalls::eventfd(0));
    ASSERT_OK_AND_ASSIGN(
        auto sockets, bedrock::syscalls::socketpair(AF_UNIX, SOCK_STREAM, 0));
    out_ = std::move(sockets.first);
    in_ = std::move(sockets.second);
  }

  void Give(std::string_view text) {
    ASSERT_THAT(bedrock::syscalls::write(in_, text.data(), text.size()),
                IsOkAndHolds(Eq(text.size())));
  }

  template <typename T>
  void RunToEnd(Request<T> &request) {
    while (!request.result().has_value()) ASSERT_THAT(ring_.RunOnce(), IsOk());
  }

  // What goes into the one comes out of the other.
  FileDescriptor out_;
  FileDescriptor in_;
  FakeIo blocking_;
  FileDescriptor wake_;
  int wakes_ = 0;
  PollRing ring_{blocking_, wake_, [this] { ++wakes_; }};
};

TEST_F(PollRingTest, AWriteOfAnotherThreadWakesIt) {
  for (int wakes : {1, 2}) {
    ASSERT_OK_AND_ASSIGN(
        bedrock::Thread waker,
        bedrock::Thread::Start({.name = "waker"}, [this] {
          EXPECT_THAT(bedrock::syscalls::eventfd_write(wake_, 1), IsOk());
        }));
    ASSERT_THAT(ring_.RunOnce(), IsOk());
    EXPECT_THAT(wakes_, Eq(wakes));
  }
}

TEST_F(PollRingTest, ReadsWaitForTheirOwnBytes) {
  std::array<char, 2> bytes = {};
  Request<Size> first(ring_, syscalls::read(out_, bytes.data(), 1));
  Request<Size> second(ring_, syscalls::read(out_, &bytes[1], 1));
  first.Start();
  second.Start();
  EXPECT_THAT(blocking_.in_flight(), Eq(0));
  // Both are ready, and there is a byte for one.
  Give("a");
  RunToEnd(first);
  EXPECT_THAT(first.result(), Optional(IsOkAndHolds(1)));
  EXPECT_THAT(second.result(), Eq(std::nullopt));
  Give("b");
  RunToEnd(second);
  EXPECT_THAT(std::string_view(bytes.data(), bytes.size()), Eq("ab"));
}

TEST_F(PollRingTest, AWriteWaitsForRoom) {
  constexpr size_t kMoreThanASocketHolds = size_t{1} << 20;
  std::string text(kMoreThanASocketHolds, 'x');
  Request<Size> fills(ring_, Write(in_, text));
  fills.Start();
  RunToEnd(fills);
  ASSERT_THAT(fills.result(), Optional(IsOkAndHolds(Lt(text.size()))));
  Request<Size> waits(ring_, Write(in_, "y"));
  waits.Start();
  // Returns for the wake alone.
  ASSERT_THAT(bedrock::syscalls::eventfd_write(wake_, 1), IsOk());
  ASSERT_THAT(ring_.RunOnce(), IsOk());
  ASSERT_THAT(waits.result(), Eq(std::nullopt));
  std::string read(text.size(), '\0');
  ASSERT_OK_AND_ASSIGN(size_t held,
                       bedrock::syscalls::read(out_, read.data(), read.size()));
  EXPECT_THAT(fills.result(), Optional(IsOkAndHolds(held)));
  RunToEnd(waits);
  EXPECT_THAT(waits.result(), Optional(IsOkAndHolds(1)));
}

TEST_F(PollRingTest, ASocketGivesItsEnd) {
  char byte = 0;
  Request<Size> request(ring_, syscalls::read(out_, &byte, 1));
  request.Start();
  in_ = FileDescriptor();
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(0)));
}

TEST_F(PollRingTest, PollsWithoutReading) {
  Request<Number> request(ring_, Poll(out_, POLLIN));
  request.Start();
  Give("x");
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(POLLIN)));
  char byte = 0;
  EXPECT_THAT(bedrock::syscalls::read(out_, &byte, 1), IsOkAndHolds(1));
}

// It waits for ever unless the ring looks for that answer.
TEST_F(PollRingTest, ADescriptorThatIsClosedMeanwhileIsAnError) {
  Request<Number> request(ring_, Poll(out_, POLLIN));
  request.Start();
  out_ = FileDescriptor();
  RunToEnd(request);
  EXPECT_THAT(ErrnoOf(request), Eq(EBADF));
}

TEST_F(PollRingTest, CancelsWhatWaitsAndNothingElse) {
  std::array<char, 2> bytes = {};
  Request<Size> cancelled(ring_, syscalls::read(out_, bytes.data(), 1));
  Request<Size> stays(ring_, syscalls::read(out_, &bytes[1], 1));
  cancelled.Start();
  stays.Start();
  cancelled.Cancel();
  EXPECT_THAT(cancelled.result(), Eq(std::nullopt));
  RunToEnd(cancelled);
  EXPECT_THAT(ErrnoOf(cancelled), Eq(ECANCELED));
  Give("x");
  RunToEnd(stays);
  EXPECT_THAT(bytes[1], Eq('x'));
}

// poll(2) calls neither ready.
TEST_F(PollRingTest, AnswersWhatNeedsNoWait) {
  char byte = 0;
  Request<Size> nothing(ring_, syscalls::read(out_, &byte, 0));
  // Too small for its 8 bytes.
  Request<Size> refused(ring_, syscalls::read(wake_, &byte, 1));
  nothing.Start();
  refused.Start();
  ASSERT_THAT(ring_.RunOnce(), IsOk());
  EXPECT_THAT(nothing.result(), Optional(IsOkAndHolds(0)));
  EXPECT_THAT(ErrnoOf(refused), Eq(EINVAL));
}

Co<absl::Status> ReadZeros(const FileDescriptor &fd) {
  absl::Status status = absl::OkStatus();
  while (status.ok()) {
    char byte = 0;
    absl::StatusOr<size_t> got = co_await syscalls::read(fd, &byte, 1);
    status = got.status();
  }
  co_return status;
}

// Without that RunOnce never returns.
TEST_F(PollRingTest, OneThatNeverWaitsLeavesTheOthersTheirTurns) {
  ASSERT_OK_AND_ASSIGN(
      FileDescriptor zeros,
      bedrock::syscalls::openat(DirFd::kCwd, "/dev/zero", O_RDONLY));
  Request<absl::Status> reads(ring_, ReadZeros(zeros));
  reads.Start();
  ASSERT_THAT(bedrock::syscalls::eventfd_write(wake_, 1), IsOk());
  ASSERT_THAT(ring_.RunOnce(), IsOk());
  EXPECT_THAT(wakes_, Eq(1));
  EXPECT_THAT(reads.result(), Eq(std::nullopt));
  reads.Cancel();
  RunToEnd(reads);
  EXPECT_THAT(bedrock::StatusToErrno(reads.result().value_or(absl::OkStatus())),
              Eq(ECANCELED));
}

Co<int> Nothing() { co_return 0; }
Co<int> CountTo(int end) {
  int count = 0;
  while (count < end) count += 1 + co_await Nothing();
  co_return count;
}

TEST_F(PollRingTest, DoesNotSleepWhileACoroutineCanGoOn) {
  // More than one turn, and nothing else that would wake the ring.
  constexpr int kMany = 2 * Turns::kHandovers;
  Request<int> request(ring_, CountTo(kMany));
  request.Start();
  EXPECT_THAT(request.result(), Eq(std::nullopt));
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(kMany));
}

TEST_F(PollRingTest, PassesTheErrorOfATransferOn) {
  char byte = 0;
  Request<Size> request(ring_, syscalls::read(out_, &byte, 1));
  request.Start();
  // An end with something unread is a reset.
  ASSERT_THAT(bedrock::syscalls::write(out_, "x", 1), IsOkAndHolds(1));
  in_ = FileDescriptor();
  RunToEnd(request);
  EXPECT_THAT(ErrnoOf(request), Eq(ECONNRESET));
}

// The kernel calls such a socket ready for good, and has nothing to read.
TEST_F(PollRingTest, TheOtherIoGetsWhatIsReadyInVain) {
  ASSERT_OK_AND_ASSIGN(auto sockets,
                       bedrock::syscalls::socketpair(AF_UNIX, SOCK_DGRAM, 0));
  auto &[out, in] = sockets;
  char byte = 0;
  Request<Size> request(ring_, syscalls::read(out, &byte, 1));
  request.Start();
  ASSERT_THAT(bedrock::syscalls::shutdown(out, SHUT_RD), IsOk());
  while (blocking_.in_flight() == 0) ASSERT_THAT(ring_.RunOnce(), IsOk());
  blocking_.Finish(0);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(0)));
}

// For a container, as a Request does not move.
struct ByteRead {
  ByteRead(PollRing &ring, const FileDescriptor &fd, char &byte)
      : request(ring, syscalls::read(fd, &byte, 1)) {}

  Request<Size> request;
};

TEST_F(PollRingTest, OneThatOthersAreAlwaysFasterThanStays) {
  // The oldest gets each byte, and the last is ready in vain with each.
  constexpr int kMany = 40;
  std::array<char, kMany> bytes = {};
  std::deque<ByteRead> reads;
  for (char &byte : bytes) {
    reads.emplace_back(ring_, out_, byte).request.Start();
  }
  for (ByteRead &read : reads) {
    Give("x");
    RunToEnd(read.request);
    EXPECT_THAT(read.request.result(), Optional(IsOkAndHolds(1)));
  }
  EXPECT_THAT(blocking_.in_flight(), Eq(0));
}

TEST_F(PollRingTest, APipeAndAnEventfdWaitHere) {
  std::string path = absl::StrCat(::testing::TempDir(), "/pipe");
  ASSERT_THAT(
      bedrock::syscalls::mknodat(DirFd::kCwd, path, S_IFIFO | S_IRWXU, 0),
      IsOk());
  ASSERT_OK_AND_ASSIGN(FileDescriptor pipe,
                       bedrock::syscalls::openat(DirFd::kCwd, path, O_RDWR));
  ASSERT_OK_AND_ASSIGN(FileDescriptor event, bedrock::syscalls::eventfd(0));
  char byte = 0;
  std::array<char, sizeof(uint64_t)> count = {};
  Request<Size> of_pipe(ring_, syscalls::read(pipe, &byte, 1));
  Request<Size> of_event(ring_,
                         syscalls::read(event, count.data(), count.size()));
  of_pipe.Start();
  of_event.Start();
  EXPECT_THAT(blocking_.in_flight(), Eq(0));
  ASSERT_THAT(bedrock::syscalls::write(pipe, "x", 1), IsOkAndHolds(1));
  ASSERT_THAT(bedrock::syscalls::eventfd_write(event, 1), IsOk());
  // A kernel without RWF_NOWAIT for pipes has the read made there.
  blocking_.FinishAtOnce();
  RunToEnd(of_pipe);
  RunToEnd(of_event);
  EXPECT_THAT(of_pipe.result(), Optional(IsOkAndHolds(1)));
  EXPECT_THAT(of_event.result(), Optional(IsOkAndHolds(count.size())));
}

// As a Ring does (ringwork/syscalls.h).
TEST_F(PollRingTest, IgnoresTheOffsetOfASocket) {
  char byte = 0;
  Request<Size> request(ring_, syscalls::pread(out_, &byte, 1, 0));
  request.Start();
  Give("x");
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(1)));
}

TEST_F(PollRingTest, PollsForAHangupAlone) {
  Request<Number> request(ring_, Poll(out_, 0));
  request.Start();
  in_ = FileDescriptor();
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(POLLHUP)));
}

TEST_F(PollRingTest, WhatIsCancelledTakesNothing) {
  char byte = 0;
  Request<Size> request(ring_, syscalls::read(out_, &byte, 1));
  request.Start();
  request.Cancel();
  Give("x");
  RunToEnd(request);
  EXPECT_THAT(ErrnoOf(request), Eq(ECANCELED));
  EXPECT_THAT(bedrock::syscalls::read(out_, &byte, 1), IsOkAndHolds(1));
}

Co<Number> Entry(const io_uring_sqe &sqe, const FileDescriptor &fd) {
  co_return co_await OnRing(
      "entry",
      [&](RingEntry &entry) {
        entry.sqe = sqe;
        entry.SetFd(fd);
      },
      [] { return -EXDEV; });
}

TEST_F(PollRingTest, TheOtherIoGetsWhatThisDoesNotKnow) {
  char byte = 0;
  io_uring_sqe read = {};
  io_uring_prep_read(&read, -1, &byte, 1, 0);
  std::array entries = {read, read, read, io_uring_sqe{}, io_uring_sqe{}};
  auto &[flagged, urgent, spinning, repeated, sync] = entries;
  flagged.flags = IOSQE_ASYNC;
  urgent.ioprio = 1;
  spinning.rw_flags = RWF_HIPRI;
  io_uring_prep_poll_multishot(&repeated, -1, POLLIN);
  io_uring_prep_fsync(&sync, -1, 0);
  Give("x");
  blocking_.FinishAtOnce();
  for (const io_uring_sqe &entry : entries) {
    Request<Number> request(ring_, Entry(entry, out_));
    request.Start();
    EXPECT_THAT(ErrnoOf(request), Eq(EXDEV));
  }
}

// Each of these could hold the thread, or wait for an event that never comes.
TEST_F(PollRingTest, TheOtherIoGetsWhatPollDoesNotTell) {
  ASSERT_OK_AND_ASSIGN(
      FileDescriptor file,
      bedrock::syscalls::openat(DirFd::kCwd, "/proc/self/exe", O_RDONLY));
  ASSERT_OK_AND_ASSIGN(
      FileDescriptor write_only,
      bedrock::syscalls::openat(DirFd::kCwd, "/dev/null", O_WRONLY));
  char byte = 0;
  FileDescriptor closed;
  std::array reads = {
      Request<Size>(ring_, syscalls::read(file, &byte, 1)),
      Request<Size>(ring_, syscalls::read(write_only, &byte, 1)),
      Request<Size>(ring_, syscalls::read(closed, &byte, 1))};
  for (Request<Size> &read : reads) read.Start();
  ASSERT_THAT(blocking_.in_flight(), Eq(reads.size()));
  reads[0].Cancel();
  EXPECT_TRUE(blocking_.cancelled(0));
  EXPECT_FALSE(blocking_.cancelled(1));
  for (size_t i = 0; i < reads.size(); ++i) blocking_.Finish(0);
  EXPECT_THAT(reads[0].result(), Optional(IsOkAndHolds(1)));
  EXPECT_THAT(ErrnoOf(reads[1]), Eq(EBADF));
  EXPECT_THAT(ErrnoOf(reads[2]), Eq(EBADF));
}

TEST_F(PollRingTest, ANumberThatIsNotOpenIsAnError) {
  bedrock::BorrowedFd not_open(std::numeric_limits<int>::max());
  char byte = 0;
  Request<Size> request(ring_, syscalls::pread(not_open.get(), &byte, 1, 0));
  request.Start();
  ASSERT_THAT(blocking_.in_flight(), Eq(1));
  blocking_.Finish(0);
  EXPECT_THAT(ErrnoOf(request), Eq(EBADF));
}

TEST_F(PollRingTest, ReadsHereWhatIsInMemory) {
  ASSERT_OK_AND_ASSIGN(
      FileDescriptor file,
      bedrock::syscalls::openat(DirFd::kCwd, "/proc/self/exe", O_RDONLY));
  std::array<char, 2> bytes = {};
  // Now it is there.
  ASSERT_THAT(bedrock::syscalls::pread(file, bytes.data(), bytes.size(), 0),
              IsOkAndHolds(bytes.size()));
  Request<Size> request(ring_,
                        syscalls::pread(file, bytes.data(), bytes.size(), 0));
  request.Start();
  ASSERT_THAT(blocking_.in_flight(), Eq(0));
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(bytes.size())));
  // That waits for the disk. Not yet if the file is still to be written.
  ASSERT_THAT(bedrock::syscalls::fsync(file), IsOk());
  ASSERT_THAT(bedrock::syscalls::fcntl<F_SETFL>(file, O_DIRECT), IsOk());
  constexpr size_t kBlock = 4096;
  alignas(kBlock) std::array<char, kBlock> block = {};
  Request<Size> direct(ring_,
                       syscalls::pread(file, block.data(), block.size(), 0));
  direct.Start();
  ASSERT_THAT(blocking_.in_flight(), Eq(1));
  blocking_.Finish(0);
  ASSERT_THAT(bedrock::syscalls::fcntl<F_SETFL>(file, 0), IsOk());
  // Fewer bytes than were asked for may be the end, or may not.
  ASSERT_OK_AND_ASSIGN(struct stat about, bedrock::syscalls::fstat(file));
  Request<Size> last(ring_, syscalls::pread(file, bytes.data(), bytes.size(),
                                            about.st_size - 1));
  last.Start();
  ASSERT_THAT(blocking_.in_flight(), Eq(1));
  blocking_.Finish(0);
  EXPECT_THAT(last.result(), Optional(IsOkAndHolds(1)));
}

// /dev/full has no RWF_NOWAIT, as pipes had none before Linux 6.4.
TEST_F(PollRingTest, TheOtherIoGetsAReadyFileThatMightWait) {
  ASSERT_OK_AND_ASSIGN(
      FileDescriptor full,
      bedrock::syscalls::openat(DirFd::kCwd, "/dev/full", O_RDONLY));
  char byte = 'x';
  Request<Size> request(ring_, syscalls::read(full, &byte, 1));
  request.Start();
  EXPECT_THAT(blocking_.in_flight(), Eq(0));
  ASSERT_THAT(ring_.RunOnce(), IsOk());
  ASSERT_THAT(blocking_.in_flight(), Eq(1));
  blocking_.Finish(0);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(1)));
  EXPECT_THAT(byte, Eq('\0'));
}

TEST_F(PollRingTest, TheOtherIoMayAnswerAtOnce) {
  ASSERT_OK_AND_ASSIGN(
      FileDescriptor full,
      bedrock::syscalls::openat(DirFd::kCwd, "/dev/full", O_RDONLY));
  char byte = 'x';
  Request<Size> request(ring_, syscalls::read(full, &byte, 1));
  request.Start();
  blocking_.FinishAtOnce();
  RunToEnd(request);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(1)));
}

TEST_F(PollRingTest, ReturnsAfterASignal) {
  ASSERT_THAT(bedrock::syscalls::sigaction(SIGUSR1, [](int) {}), IsOk());
  std::atomic<bool> returned = false;
  // Again and again, as one may come before the wait begins. The kernel gives
  // it to the main thread, which is this one, unless that blocks it.
  ASSERT_OK_AND_ASSIGN(
      bedrock::Thread signaller,
      bedrock::Thread::Start({.name = "signaller"}, [&] {
        while (!returned) {
          EXPECT_THAT(
              bedrock::syscalls::kill(bedrock::syscalls::getpid(), SIGUSR1),
              IsOk());
        }
      }));
  EXPECT_THAT(ring_.RunOnce(), IsOk());
  returned = true;
}

}  // namespace
}  // namespace co

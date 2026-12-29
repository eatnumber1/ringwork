// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <bits/types/struct_iovec.h>
#include <fcntl.h>
#include <liburing.h>
#include <liburing/io_uring.h>
#include <sys/stat.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/blocking.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"
#include "ringwork/registered_buffer.h"
#include "ringwork/ring.h"
#include "ringwork/syscalls.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::bedrock::FileDescriptor;
using ::testing::Eq;
using Size = absl::StatusOr<size_t>;

// A ring of its own with `memory` at kPlace of its table. In a Ring only the
// drivers of the kernel put something there.
class RingWithABuffer final : public Io {
 public:
  // chosen: not the first, which a forgotten place would be.
  static constexpr uint16_t kPlace = 3;

  explicit RingWithABuffer(std::span<char> memory)
      // What the kernel has for such memory is its address.
      : base_(reinterpret_cast<uintptr_t>(memory.data())) {
    EXPECT_THAT(io_uring_queue_init(1, &ring_, IORING_SETUP_SQE128), Eq(0));
    EXPECT_THAT(io_uring_register_buffers_sparse(&ring_, kPlace + 1), Eq(0));
    iovec buffer = {.iov_base = memory.data(), .iov_len = memory.size()};
    EXPECT_THAT(io_uring_register_buffers_update_tag(&ring_, kPlace, &buffer,
                                                     nullptr, 1),
                Eq(1));
  }
  RingWithABuffer(const RingWithABuffer &) = delete;
  RingWithABuffer &operator=(const RingWithABuffer &) = delete;
  RingWithABuffer(RingWithABuffer &&) = delete;
  RingWithABuffer &operator=(RingWithABuffer &&) = delete;
  ~RingWithABuffer() override { io_uring_queue_exit(&ring_); }

  std::optional<int> Submit(Operation &operation) override {
    std::optional<RingEntry> entry = operation.Entry();
    if (!entry.has_value()) return -ENOSYS;
    entry->sqe.addr += base_;
    *reinterpret_cast<RingEntry *>(io_uring_get_sqe(&ring_)) = *entry;
    return bedrock::BlockOnPurpose("only this coroutine is on the thread",
                                   [this] { return Complete(); });
  }
  void Cancel(Operation & /*operation*/) override {}
  Inbox &inbox() override { return inbox_; }

 private:
  // Submits what is prepared, and waits for its result.
  int Complete() {
    if (int submitted = io_uring_submit(&ring_); submitted < 0) {
      return submitted;
    }
    io_uring_cqe *absl_nullable completion = nullptr;
    if (int error = io_uring_wait_cqe(&ring_, &completion); error < 0) {
      return error;
    }
    int result = completion->res;
    io_uring_cqe_seen(&ring_, completion);
    return result;
  }

  uintptr_t base_;
  io_uring ring_ = {};
  Inbox inbox_{[] {}};
};

// What `task` gives on an `io` that answers at once.
Size ResultOf(Io &io, Co<Size> task) {
  Request<Size> request(io, Co<Size>(task.Release()));
  request.Start();
  return request.result().value_or(absl::InternalError("It has not ended"));
}

class RegisteredBufferTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_OK_AND_ASSIGN(file_, bedrock::syscalls::openat(
                                    bedrock::DirFd::kCwd, ::testing::TempDir(),
                                    O_RDWR | O_TMPFILE, S_IRUSR | S_IWUSR));
    ASSERT_THAT(bedrock::syscalls::pwrite(file_, kText.data(), kText.size(), 0),
                IsOkAndHolds(Eq(kText.size())));
  }

  static constexpr std::string_view kText = "hello";

  FileDescriptor file_;
};

// No proof tried: it is the kernel that finds the memory.
TEST_F(RegisteredBufferTest, PartsOfItAreReadAndWritten) {
  std::string memory = "abcdefgh";
  RingWithABuffer ring(memory);
  syscalls::RegisteredBuffer whole = {.place = RingWithABuffer::kPlace,
                                      .size = memory.size()};
  // The file ends before the buffer does.
  EXPECT_THAT(ResultOf(ring, syscalls::pread(file_, whole.After(2), 1)),
              IsOkAndHolds(Eq(4u)));
  EXPECT_THAT(memory, Eq("abellogh"));
  EXPECT_THAT(ResultOf(ring, syscalls::pwrite(file_, whole.After(6), 1)),
              IsOkAndHolds(Eq(2u)));
  std::string text(kText.size(), ' ');
  ASSERT_THAT(bedrock::syscalls::pread(file_, text.data(), text.size(), 0),
              IsOkAndHolds(Eq(text.size())));
  EXPECT_THAT(text, Eq("hghlo"));
}

// No proof tried: as the test above.
TEST_F(RegisteredBufferTest, WhatHasNoMemoryIsAnError) {
  std::string memory = "a";
  RingWithABuffer ring(memory);
  FakeIo no_ring;
  no_ring.FinishAtOnce();
  constexpr syscalls::RegisteredBuffer kEmptyPlace = {.size = 1};
  auto error_of = [](Io &io, Co<Size> task) {
    return bedrock::StatusToErrno(
        ResultOf(io, Co<Size>(task.Release())).status());
  };
  EXPECT_THAT(error_of(ring, syscalls::pread(file_, kEmptyPlace, 0)),
              Eq(EFAULT));
  EXPECT_THAT(error_of(ring, syscalls::pwrite(file_, kEmptyPlace, 0)),
              Eq(EFAULT));
  EXPECT_THAT(error_of(no_ring, syscalls::pread(file_, kEmptyPlace, 0)),
              Eq(EOPNOTSUPP));
  EXPECT_THAT(error_of(no_ring, syscalls::pwrite(file_, kEmptyPlace, 0)),
              Eq(EOPNOTSUPP));
  // The ring would take the offset of the file itself.
  EXPECT_THAT(error_of(ring, syscalls::pread(file_, kEmptyPlace, -1)),
              Eq(EINVAL));
  EXPECT_THAT(error_of(ring, syscalls::pwrite(file_, kEmptyPlace, -1)),
              Eq(EINVAL));
}

// No proof tried: what a ring takes is the kernel's to say.
TEST(BufferTableTest, IsMadeOnceOfTheLargestSize) {
  FakeIo blocking;
  ASSERT_OK_AND_ASSIGN(FileDescriptor wake, bedrock::syscalls::eventfd(0));
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<Ring> ring,
                       Ring::Create(1, blocking, wake, [] {}));
  EXPECT_THAT(
      bedrock::StatusToErrno(ring->MakeBufferTable(Ring::kMostBuffers + 1)),
      Eq(EINVAL));
  ASSERT_THAT(ring->MakeBufferTable(Ring::kMostBuffers), IsOk());
  EXPECT_THAT(bedrock::StatusToErrno(ring->MakeBufferTable(1)), Eq(EBUSY));
}

}  // namespace
}  // namespace co

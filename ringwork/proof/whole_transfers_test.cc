// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// PreadAll and PwriteAll for every answer of the kernel: each call goes on
// where the last one has ended, and the result is that of the whole.
//
// Not covered: more than kBytes bytes, or more than kMostCalls calls; and which
// descriptor the calls are on, as these functions know of one alone.
#include "ringwork/whole_transfers.h"

#include <liburing/io_uring.h>
#include <sys/types.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/status.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/io.h"

namespace co {
namespace {

using ::bedrock::Any32UpTo;
using ::bedrock::Either;

constexpr uint32_t kMaxErrno = 4095;  // include/linux/err.h (Linux v6.18)
constexpr size_t kBytes = 3;
constexpr size_t kMostCalls = 4;

// Answers what the kernel may.
class AnyKernel final : public Io {
 public:
  // Expects the operations to be `opcode`, on `data` and from `offset` on.
  AnyKernel(io_uring_op opcode, const void *absl_nonnull data, off_t offset)
      : opcode_(opcode),
        data_(reinterpret_cast<uintptr_t>(data)),
        offset_(offset) {}

  std::optional<int> Submit(Operation &operation) override {
    // A run that goes on for longer is none of those that are proved.
    if (calls_ == kMostCalls) return std::nullopt;
    ++calls_;
    EXPECT_FALSE(over_);
    std::optional<RingEntry> entry = operation.Entry();
    EXPECT_TRUE(entry.has_value());
    if (!entry.has_value()) return std::nullopt;
    EXPECT_TRUE(entry->sqe.opcode == opcode_);
    EXPECT_TRUE(entry->sqe.addr == data_ + done_);
    EXPECT_TRUE(entry->sqe.len == kBytes - done_);
    EXPECT_TRUE(entry->sqe.off == static_cast<uint64_t>(offset_) + done_);
    if (Either("fails")) {
      int error = 1 + static_cast<int>(Any32UpTo("errno", kMaxErrno - 1));
      if (error != EINTR) {
        over_ = true;
        error_ = error;
      }
      return -error;
    }
    auto some = Any32UpTo("some", static_cast<uint32_t>(kBytes - done_));
    done_ += some;
    over_ = some == 0 || done_ == kBytes;
    return static_cast<int>(some);
  }
  void Cancel(Operation & /*operation*/) override {}
  // Nothing here is answered by another thread.
  Inbox &inbox() override { __builtin_trap(); }

  bool over() const { return over_; }
  size_t done() const { return done_; }
  size_t calls() const { return calls_; }
  // 0 if none.
  int error() const { return error_; }

 private:
  const io_uring_op opcode_;
  const uintptr_t data_;
  const off_t offset_;
  size_t calls_ = 0;
  size_t done_ = 0;
  bool over_ = false;
  int error_ = 0;
};

// Any that is far enough from the largest.
off_t AnyOffset() { return static_cast<off_t>(bedrock::Any64("offset") >> 2U); }

PROVED_TEST(WholeTransfersTest, PreadAllReadsToTheEnd) {
  std::array<std::byte, kBytes> data = {};
  bedrock::FileDescriptor fd;
  off_t offset = AnyOffset();
  AnyKernel kernel(IORING_OP_READ, data.data(), offset);
  Request<absl::StatusOr<size_t>> request(
      kernel, PreadAll(fd, std::span(data), offset));
  request.Start();
  std::optional<absl::StatusOr<size_t>> &result = request.result();
  EXPECT_TRUE(result.has_value() == kernel.over());
  if (!result.has_value()) return;
  EXPECT_TRUE(result->ok() == (kernel.error() == 0));
  if (result->ok()) {
    EXPECT_TRUE(**result == kernel.done());
  } else {
    EXPECT_TRUE(bedrock::StatusToErrno(result->status()) == kernel.error());
  }
  SOMETIMES(result->ok() && kernel.calls() == 3 && kernel.done() == 1);
  SOMETIMES(!result->ok() && kernel.done() == 2);
}

PROVED_TEST(WholeTransfersTest, PwriteAllWritesAllOrFails) {
  std::array<std::byte, kBytes> data = {};
  bedrock::FileDescriptor fd;
  off_t offset = AnyOffset();
  AnyKernel kernel(IORING_OP_WRITE, data.data(), offset);
  Request<absl::Status> request(kernel, PwriteAll(fd, std::span(data), offset));
  request.Start();
  std::optional<absl::Status> &result = request.result();
  EXPECT_TRUE(result.has_value() == kernel.over());
  if (!result.has_value()) return;
  EXPECT_TRUE(result->ok() == (kernel.done() == kBytes));
  if (!result->ok()) {
    int error = kernel.error() == 0 ? ENOSPC : kernel.error();
    EXPECT_TRUE(bedrock::StatusToErrno(*result) == error);
  }
  SOMETIMES(result->ok() && kernel.calls() == 4);
  SOMETIMES(!result->ok() && kernel.error() == 0);
}

}  // namespace
}  // namespace co

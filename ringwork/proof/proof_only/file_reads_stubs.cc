// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// bedrock/syscalls.h's preadv2 and pread, for the proof of ReadIfInMemory: they
// keep what they were given (file_reads.h), and answer any errno or any count.
// That the real ones make their call with these arguments, and answer as it
// does, is proved in bedrock (bedrock/syscalls_proof).
//
// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>
#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <span>

#include "absl/base/nullability.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/proof/crucible.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/status.h"
#include "ringwork/io.h"
#include "ringwork/proof/file_reads.h"

namespace co {
namespace {

constexpr uint32_t kMostErrno = 4095;  // include/linux/err.h:MAX_ERRNO

absl::StatusOr<size_t> Answer(FileRead &read, const bedrock::FileDescriptor &fd,
                              const void *absl_nullable data, size_t size,
                              off_t offset, int flags) {
  RingEntry entry = {};
  entry.SetFd(fd);
  read = {.calls = read.calls + 1,
          .file = entry.sqe.fd,
          .data = data,
          .size = size,
          .offset = offset,
          .flags = flags,
          .error = static_cast<int>(bedrock::Any32UpTo("errno", kMostErrno)),
          .count = bedrock::Any64("count")};
  if (read.error != 0) return bedrock::ErrnoToStatus(read.error, "read");
  return read.count;
}

}  // namespace

// NOLINTBEGIN(misc-use-internal-linkage): the linker resolves the names.
absl::StatusOr<size_t>
Preadv2(const bedrock::FileDescriptor &fd, std::span<const struct iovec> iov, off_t offset, int flags) __asm__(
    "_ZN7bedrock8syscalls7preadv2ERKNS_14FileDescriptorE"
    "NSt3__14spanIK5iovecLm18446744073709551615EEEli");
absl::StatusOr<size_t> Preadv2(const bedrock::FileDescriptor &fd,
                               std::span<const struct iovec> iov, off_t offset,
                               int flags) {
  bedrock::CrucibleAssert(static_cast<uint8_t>(iov.size() == 1), "one-part", 0);
  return Answer(g_file_reads.preadv2, fd, iov.front().iov_base,
                iov.front().iov_len, offset, flags);
}

absl::StatusOr<size_t>
Pread(const bedrock::FileDescriptor &fd, void *absl_nonnull data, size_t size, off_t offset) __asm__(
    "_ZN7bedrock8syscalls5preadERKNS_14FileDescriptorE"
    "Pvml");
absl::StatusOr<size_t> Pread(const bedrock::FileDescriptor &fd,
                             void *absl_nonnull data, size_t size,
                             off_t offset) {
  return Answer(g_file_reads.pread, fd, data, size, offset, 0);
}
// NOLINTEND(misc-use-internal-linkage)

}  // namespace co

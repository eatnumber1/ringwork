// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/read_in_memory.h"

#include <sys/types.h>
// include-cleaner attributes struct iovec to this header, not <sys/uio.h>.
#include <bits/types/struct_iovec.h>
#include <sys/uio.h>

#include <cerrno>
#include <cstddef>
#include <optional>
#include <span>
#include <utility>

#include "absl/container/fixed_array.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "ringwork/co.h"
#include "ringwork/run_in_memory.h"
#include "ringwork/status_macros.h"
#include "ringwork/syscalls.h"

namespace co {
namespace {

// Brings `page` into memory. At the file's end there is nothing to bring, and
// the next call sees that.
Co<absl::Status> Fetch(MissedPage page) {
  absl::FixedArray<std::byte> unused(page.size);
  bedrock::BorrowedFd file(page.file);
  co_return (co_await syscalls::pread(file.get(), unused.data(), unused.size(),
                                      page.offset))
      .status();
}

}  // namespace

Co<absl::Status> ReadInMemory(absl::FunctionRef<absl::Status()> call,
                              absl::FunctionRef<absl::Status()> blocking) {
  for (int calls = 0; calls < kMostCalls; ++calls) {
    bool missed = false;
    MissedPage page;
    absl::Status status = absl::OkStatus();
    {
      RunInMemory run;
      status = call();
      missed = run.missed();
      page = run.page();
    }
    // With a page missed the status says nothing: the library may have hidden
    // the error.
    if (!missed) co_return status;
    CO_RETURN_IF_ERROR(co_await Fetch(page));
  }
  std::optional<absl::Status> status;
  CO_RETURN_IF_ERROR((co_await Blocking([&] {
                       status.emplace(blocking());
                       return 0;
                     })).status());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access): the call has been made
  co_return *std::move(status);
}

absl::StatusOr<size_t> ReadIfInMemory(int file, std::span<std::byte> data,
                                      off_t offset) {
  bedrock::BorrowedFd borrowed(file);
  const bedrock::FileDescriptor &fd = borrowed.get();
  RunInMemory *const run = RunInMemory::Current();
  if (run != nullptr) {
    struct iovec part = {.iov_base = data.data(), .iov_len = data.size()};
    absl::StatusOr<size_t> got = bedrock::syscalls::preadv2(
        fd, bedrock::SpanOf(&part, 1), offset, RWF_NOWAIT);
    int error = bedrock::StatusToErrno(got.status());
    if (error == EAGAIN) {
      run->Miss({.file = file, .offset = offset, .size = data.size()});
    }
    if (error != EOPNOTSUPP) return got;
  }
  return bedrock::syscalls::pread(fd, data.data(), data.size(), offset);
}

}  // namespace co

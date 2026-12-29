// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/whole_transfers.h"

#include <sys/types.h>

#include <cerrno>
#include <cstddef>
#include <span>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "ringwork/co.h"
#include "ringwork/syscalls.h"

namespace co {

Co<absl::StatusOr<size_t>> PreadAll(const bedrock::FileDescriptor &fd,
                                    std::span<std::byte> data, off_t offset) {
  size_t done = 0;
  while (done < data.size()) {
    std::span<std::byte> rest = data.subspan(done);
    absl::StatusOr<size_t> got = co_await syscalls::pread(
        fd, rest.data(), rest.size(), offset + static_cast<off_t>(done));
    if (!got.ok()) {
      if (bedrock::StatusToErrno(got.status()) == EINTR) continue;
      co_return got.status();
    }
    if (*got == 0) break;
    done += *got;
  }
  co_return done;
}

Co<absl::Status> PwriteAll(const bedrock::FileDescriptor &fd,
                           std::span<const std::byte> data, off_t offset) {
  size_t done = 0;
  while (done < data.size()) {
    std::span<const std::byte> rest = data.subspan(done);
    absl::StatusOr<size_t> put = co_await syscalls::pwrite(
        fd, rest.data(), rest.size(), offset + static_cast<off_t>(done));
    if (!put.ok()) {
      if (bedrock::StatusToErrno(put.status()) == EINTR) continue;
      co_return put.status();
    }
    if (*put == 0) co_return bedrock::ErrnoToStatus(ENOSPC, "pwrite");
    done += *put;
  }
  co_return absl::OkStatus();
}

}  // namespace co

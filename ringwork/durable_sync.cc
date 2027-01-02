// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/durable_sync.h"

#include <cerrno>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/status.h"
#include "ringwork/co.h"
#include "ringwork/sqlite_open.h"
#include "ringwork/syscalls.h"

namespace co {

Co<absl::Status> DurableSync::Sync(bool data_only) {
  if (error_ != 0) {
    co_return bedrock::ErrnoToStatus(error_, "an earlier sync failed");
  }
  if (co_await IsCancelled()) {
    co_return bedrock::ErrnoToStatus(ECANCELED, "The request is cancelled");
  }
  co_return co_await Shielded(SyncToEnd(data_only));
}

Co<absl::Status> DurableSync::SyncToEnd(bool data_only) {
  absl::Status synced = data_only ? co_await syscalls::fdatasync(fd_)
                                  : co_await syscalls::fsync(fd_);
  if (synced.ok() && directory_too_) {
    absl::StatusOr<int> error = co_await Blocking([&] {
      absl::StatusOr<int> of_fsync = SyncDirectoryOf(path_);
      return of_fsync.ok() ? *of_fsync
                           : -bedrock::StatusToErrno(of_fsync.status());
    });
    // No fsync ran, so nothing is lost, and the next Sync tries again.
    if (!error.ok()) co_return error.status();
    directory_too_ = false;
    synced = bedrock::ErrnoToStatus(*error, "fsync of a new file's directory");
  }
  error_ = bedrock::StatusToErrno(synced);
  co_return synced;
}

}  // namespace co

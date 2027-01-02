// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/durable_sync.h"

#include <cerrno>

#include "absl/status/status.h"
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
    synced = (co_await Blocking([&] {
               return -bedrock::StatusToErrno(SyncDirectoryOf(path_));
             })).status();
    directory_too_ = false;
  }
  error_ = bedrock::StatusToErrno(synced);
  co_return synced;
}

}  // namespace co

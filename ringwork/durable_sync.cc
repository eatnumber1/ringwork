// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/durable_sync.h"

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

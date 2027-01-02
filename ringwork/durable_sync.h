// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_DURABLE_SYNC_H_
#define RINGWORK_DURABLE_SYNC_H_

#include <string_view>

#include "absl/status/status.h"
#include "bedrock/syscalls.h"
#include "ringwork/co.h"

namespace co {

// The syncs of one open file. Linux calls a page that it could not write clean,
// and tells each descriptor once (fsync(2), NOTES; mm/filemap.c:
// file_check_and_advance_wb_err, Linux v6.18). So after a failure the kernel's
// next answer is OK, and the write is lost. Here each sync after one that has
// failed fails too, with the same errno.
class DurableSync {
 public:
  // `path` is that of `fd`, and both outlive this. `directory_too`: the file is
  // new, and the first sync is to make its name durable as well.
  DurableSync(const bedrock::FileDescriptor &fd, std::string_view path,
              bool directory_too)
      : fd_(fd), path_(path), directory_too_(directory_too) {}
  DurableSync(const DurableSync &) = delete;
  DurableSync &operator=(const DurableSync &) = delete;
  DurableSync(DurableSync &&) = delete;
  DurableSync &operator=(DurableSync &&) = delete;
  ~DurableSync() = default;

  // OK if each write that has ended is on the disk, with the size that it gave
  // the file. `data_only`: without the times (fdatasync(2)). One at a time. A
  // cancelled request does not begin one, and so leaves no failure behind. One
  // that has begun runs to its end, for its answer is told once. If only the
  // directory can't be opened, the next one tries that again.
  Co<absl::Status> Sync(bool data_only);

 private:
  Co<absl::Status> SyncToEnd(bool data_only);

  friend class DurableSyncProof;  // ringwork/proof/durable_sync_test.cc

  const bedrock::FileDescriptor &fd_;
  const std::string_view path_;
  bool directory_too_;
  // The errno of the sync that failed, or 0.
  int error_ = 0;
};

}  // namespace co

#endif  // RINGWORK_DURABLE_SYNC_H_

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_WHOLE_TRANSFERS_H_
#define RINGWORK_WHOLE_TRANSFERS_H_

#include <sys/types.h>

#include <cstddef>
#include <span>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/syscalls.h"
#include "ringwork/co.h"

namespace co {

// pread(2) until `data` is full or the file ends, also after a signal. Gives
// how much it has read.
Co<absl::StatusOr<size_t>> PreadAll(const bedrock::FileDescriptor &fd,
                                    std::span<std::byte> data, off_t offset);

// pwrite(2) until all of `data` is written, also after a signal. ENOSPC if the
// file takes nothing and gives no reason.
Co<absl::Status> PwriteAll(const bedrock::FileDescriptor &fd,
                           std::span<const std::byte> data, off_t offset);

}  // namespace co

#endif  // RINGWORK_WHOLE_TRANSFERS_H_

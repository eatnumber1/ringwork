// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Abseil's RETURN_IF_ERROR and ASSIGN_OR_RETURN (absl/status/status_macros.h)
// for coroutines, which end by co_return:
//
//   Co<absl::StatusOr<uint64_t>> SizeOf(BorrowedFd dir, std::string_view name)
//   {
//     CO_RETURN_IF_ERROR(co_await registered->Wait()) << "for " << name;
//     CO_ASSIGN_OR_RETURN(struct statx found,
//                         co_await syscalls::statx(dir, name, 0, STATX_SIZE));
//     co_return found.stx_size;
//   }
//
// All that Abseil says about its own holds for these too, such as the third
// argument of the second. A Generator ends with the error as its status().

#ifndef RINGWORK_STATUS_MACROS_H_
#define RINGWORK_STATUS_MACROS_H_

#include "absl/status/status_macros.h"

// Abseil's implementation takes the keyword, but it has no public macro that
// passes this one. Should an update take that away, nothing here compiles.
// russ approved the name (lint/approved_macros.txt).
// NOLINTNEXTLINE(readability-identifier-naming)
#define CO_RETURN_IF_ERROR(expr) \
  ABSL_INTERNAL_STATUS_MACROS_RETURN_IF_ERROR_IMPL_(co_return, expr)

// russ approved the name (lint/approved_macros.txt).
// NOLINTNEXTLINE(readability-identifier-naming)
#define CO_ASSIGN_OR_RETURN(...) \
  ABSL_INTERNAL_STATUS_MACROS_ASSIGN_OR_RETURN_IMPL_(co_return, __VA_ARGS__)

#endif  // RINGWORK_STATUS_MACROS_H_

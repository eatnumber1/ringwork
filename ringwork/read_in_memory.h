// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Reads by a library that cannot wait as a coroutine does, such as SQLite
// (ringwork/sqlite.h): its frames are not a coroutine's.
//
// The library's reads go through ReadIfInMemory, which takes only what is in
// memory. When a page is not, the library gives up with an error, the ring
// brings the page into memory, and the library is called again.
#ifndef RINGWORK_READ_IN_MEMORY_H_
#define RINGWORK_READ_IN_MEMORY_H_

#include <sys/types.h>

#include <cstddef>
#include <span>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "ringwork/co.h"

namespace co {

// Calls `call` until all that it reads is in memory, and gives its status. It
// runs at least once on this thread, and may run again after any part of it, so
// it only reads, and begins its results anew. An error that it meets may be a
// page that is not in memory, so it does no more about it than to give it back.
//
// After kMostCalls it runs `blocking` once instead, where that may block, as
// Blocking does: for a scan of many pages, or where memory is short. This
// thread may serve others meanwhile, so `blocking` shares nothing with them.
//
// What `call` reads from stays open until this has ended.
inline constexpr int kMostCalls = 4;
Co<absl::Status> ReadInMemory(absl::FunctionRef<absl::Status()> call,
                              absl::FunctionRef<absl::Status()> blocking);

// A read of a file, for the library that `call` uses: pread(2). In `call` it is
// Unavailable if some of it is not in memory, but takes the part before that.
// Elsewhere it waits.
//
// A file system that cannot say what is in memory is read as usual. tmpfs is
// one: its pages are in memory, or in swap.
absl::StatusOr<size_t> ReadIfInMemory(int file, std::span<std::byte> data,
                                      off_t offset);

}  // namespace co

#endif  // RINGWORK_READ_IN_MEMORY_H_

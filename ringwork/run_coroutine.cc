// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/run_coroutine.h"

#include <coroutine>

#if __has_feature(realtime_sanitizer)
#include <sys/resource.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "bedrock/blocking.h"
#endif

namespace co {

#if __has_feature(realtime_sanitizer)
namespace {

struct Counts {
  // How often this thread has waited, but for the waits on purpose.
  int64_t waits;
  // The page faults that had to read from a disk.
  int64_t major_faults;
  // The others. One may wait for a page that something else reads or writes.
  int64_t minor_faults;
};
Counts CountsOfThread() {
  struct rusage usage = {};
  getrusage(RUSAGE_THREAD, &usage);
  return {.waits = usage.ru_nvcsw - bedrock::WaitsOnPurpose(),
          .major_faults = usage.ru_majflt,
          .minor_faults = usage.ru_minflt};
}

void ResumeInRealTime(std::coroutine_handle<> coroutine) noexcept
    [[clang::nonblocking]] {
  coroutine.resume();
}

}  // namespace

void RunCoroutine(std::coroutine_handle<> coroutine) {
  const Counts before = CountsOfThread();
  ResumeInRealTime(coroutine);
  const Counts after = CountsOfThread();
  const int64_t waits = after.waits - before.waits;
  // Nothing tells how often a page fault waited. One that reads from a disk may
  // do so several times, and any other once.
  if (after.major_faults == before.major_faults &&
      waits > after.minor_faults - before.minor_faults) {
    std::fprintf(stderr,
                 "A coroutine blocked its thread: it waited %jd times\n",
                 intmax_t{waits});
    std::abort();
  }
}
#else
void RunCoroutine(std::coroutine_handle<> coroutine) { coroutine.resume(); }
#endif

}  // namespace co

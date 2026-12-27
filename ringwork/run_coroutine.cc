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

// How often this thread has waited, but for the waits on purpose.
int64_t Waits() {
  struct rusage usage = {};
  getrusage(RUSAGE_THREAD, &usage);
  return usage.ru_nvcsw - bedrock::WaitsOnPurpose();
}

void ResumeInRealTime(std::coroutine_handle<> coroutine) noexcept
    [[clang::nonblocking]] {
  coroutine.resume();
}

}  // namespace

void RunCoroutine(std::coroutine_handle<> coroutine) {
  const int64_t before = Waits();
  ResumeInRealTime(coroutine);
  const int64_t waits = Waits() - before;
  if (waits > 0) {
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

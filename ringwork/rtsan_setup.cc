// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What every binary of a --config=rtsan build has with it: the calls that a
// coroutine may make though RealtimeSanitizer lists them.
#if __has_feature(realtime_sanitizer)

#include <linux/futex.h>
#include <pthread.h>
#include <sys/syscall.h>

#include <atomic>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "absl/base/config.h"
#include "absl/base/nullability.h"
#include "bedrock/blocking.h"

namespace {

using ::bedrock::BlockOnPurpose;

// libc's own uses of its heap, which the wrappers below don't see.
// No name ends in $: to match one, the sanitizer writes into the pattern, and
// another thread that matches meanwhile finds nothing.
constexpr std::string_view kAllowed =
    "function-name-matches:^malloc\n"
    "function-name-matches:^calloc\n"
    "function-name-matches:^realloc\n"
    "function-name-matches:^aligned_alloc\n"
    "function-name-matches:^posix_memalign\n"
    "function-name-matches:^free\n";

// RTSan asks for its options before libc's calls work, so these are bare.
int64_t Syscall(int64_t number, int64_t first, int64_t second, int64_t third,
                int64_t fourth) {
  int64_t result = number;
  register int64_t r10 __asm__("r10") = fourth;
  __asm__ volatile("syscall"
                   : "+a"(result)
                   : "D"(first), "S"(second), "d"(third), "r"(r10)
                   : "rcx", "r11", "memory");
  return result;
}

}  // namespace

// RTSan reads its suppressions from a file, so this gives it one that every
// binary has with it.
#pragma clang diagnostic push
// The names are RTSan's and the linker's.
#pragma clang diagnostic ignored "-Wreserved-identifier"
extern "C" const char *absl_nonnull __rtsan_default_options();
extern "C" const char *absl_nonnull __rtsan_default_options() {
  // The number is high enough to be free, and below the usual limit.
  constexpr int kFile = 1000;
  static constexpr std::string_view kName = "rtsan_suppressions";
  int64_t made = Syscall(SYS_memfd_create,
                         reinterpret_cast<intptr_t>(kName.data()), 0, 0, 0);
  Syscall(SYS_write, made, reinterpret_cast<intptr_t>(kAllowed.data()),
          static_cast<int64_t>(kAllowed.size()), 0);
  Syscall(SYS_dup2, made, kFile, 0, 0);
  Syscall(SYS_close, made, 0, 0, 0);
  return "suppressions=/proc/self/fd/1000";
}

// What SQLite calls as pthread_mutex_lock and _unlock (.bazelrc). Its
// connections in coroutines have no mutex of their own, and it holds those of
// its allocator, its cache's and its lists for some instructions only.
extern "C" int RingworkSqliteMutexLock(pthread_mutex_t *absl_nonnull mutex);
extern "C" int RingworkSqliteMutexLock(pthread_mutex_t *absl_nonnull mutex) {
  return BlockOnPurpose("SQLite's mutexes are held for a moment",
                        [&] { return pthread_mutex_lock(mutex); });
}
extern "C" int RingworkSqliteMutexUnlock(pthread_mutex_t *absl_nonnull mutex);
extern "C" int RingworkSqliteMutexUnlock(pthread_mutex_t *absl_nonnull mutex) {
  return BlockOnPurpose("it wakes those that wait for the mutex",
                        [&] { return pthread_mutex_unlock(mutex); });
}

// The guard of a function's static, at its first use. It waits only for a
// thread that is making the same static. What the static's own code calls is
// still seen. A suppression by call stack would do, but asks llvm-symbolizer
// about each call, and those waits look like the coroutine's.
extern "C" int __real___cxa_guard_acquire(uint64_t *absl_nonnull guard);
extern "C" int __wrap___cxa_guard_acquire(uint64_t *absl_nonnull guard);
extern "C" int __wrap___cxa_guard_acquire(uint64_t *absl_nonnull guard) {
  return BlockOnPurpose("another thread makes the static",
                        [&] { return __real___cxa_guard_acquire(guard); });
}
extern "C" void __real___cxa_guard_release(uint64_t *absl_nonnull guard);
extern "C" void __wrap___cxa_guard_release(uint64_t *absl_nonnull guard);
extern "C" void __wrap___cxa_guard_release(uint64_t *absl_nonnull guard) {
  BlockOnPurpose("it wakes those that wait for the static",
                 [&] { __real___cxa_guard_release(guard); });
}

// The spin locks of absl, whose own versions of these are weak. In a build
// without NDEBUG there is one over all of its mutexes, which each of them
// takes, also as it goes. absl::call_once waits here too, for the thread that
// makes the call, as a function's static does above.
extern "C" void ABSL_INTERNAL_C_SYMBOL(AbslInternalSpinLockDelay)(
    std::atomic<uint32_t> *absl_nonnull lock, uint32_t value, int loop,
    int mode);
extern "C" void ABSL_INTERNAL_C_SYMBOL(AbslInternalSpinLockDelay)(
    std::atomic<uint32_t> *absl_nonnull lock, uint32_t value, int /*loop*/,
    int /*mode*/) {
  BlockOnPurpose("absl's spin locks are held for a moment", [&] {
    // Bare, because this keeps errno.
    Syscall(SYS_futex, reinterpret_cast<intptr_t>(lock), FUTEX_WAIT_PRIVATE,
            value, /*fourth=*/0);
  });
}
extern "C" void ABSL_INTERNAL_C_SYMBOL(AbslInternalSpinLockWake)(
    std::atomic<uint32_t> *absl_nonnull lock, bool all);
extern "C" void ABSL_INTERNAL_C_SYMBOL(AbslInternalSpinLockWake)(
    std::atomic<uint32_t> *absl_nonnull lock, bool all) {
  BlockOnPurpose("it wakes those that wait for the lock", [&] {
    Syscall(SYS_futex, reinterpret_cast<intptr_t>(lock), FUTEX_WAKE_PRIVATE,
            all ? INT_MAX : 1, /*fourth=*/0);
  });
}

// Memory is allowed: a coroutine's frame is on the heap, and malloc waits for
// nothing but another thread's short work.
extern "C" void *absl_nullable __real_malloc(size_t size);
extern "C" void *absl_nullable __wrap_malloc(size_t size);
extern "C" void *absl_nullable __wrap_malloc(size_t size) {
  return BlockOnPurpose("malloc's lock", [&] { return __real_malloc(size); });
}
extern "C" void *absl_nullable __real_calloc(size_t count, size_t size);
extern "C" void *absl_nullable __wrap_calloc(size_t count, size_t size);
extern "C" void *absl_nullable __wrap_calloc(size_t count, size_t size) {
  return BlockOnPurpose("malloc's lock",
                        [&] { return __real_calloc(count, size); });
}
extern "C" void *absl_nullable __real_realloc(void *absl_nullable block,
                                              size_t size);
extern "C" void *absl_nullable __wrap_realloc(void *absl_nullable block,
                                              size_t size);
extern "C" void *absl_nullable __wrap_realloc(void *absl_nullable block,
                                              size_t size) {
  return BlockOnPurpose("malloc's lock",
                        [&] { return __real_realloc(block, size); });
}
extern "C" void *absl_nullable __real_aligned_alloc(size_t alignment,
                                                    size_t size);
extern "C" void *absl_nullable __wrap_aligned_alloc(size_t alignment,
                                                    size_t size);
extern "C" void *absl_nullable __wrap_aligned_alloc(size_t alignment,
                                                    size_t size) {
  return BlockOnPurpose("malloc's lock",
                        [&] { return __real_aligned_alloc(alignment, size); });
}
extern "C" int __real_posix_memalign(void *absl_nullable *absl_nonnull block,
                                     size_t alignment, size_t size);
extern "C" int __wrap_posix_memalign(void *absl_nullable *absl_nonnull block,
                                     size_t alignment, size_t size);
extern "C" int __wrap_posix_memalign(void *absl_nullable *absl_nonnull block,
                                     size_t alignment, size_t size) {
  return BlockOnPurpose("malloc's lock", [&] {
    return __real_posix_memalign(block, alignment, size);
  });
}
extern "C" void __real_free(void *absl_nullable block);
extern "C" void __wrap_free(void *absl_nullable block);
extern "C" void __wrap_free(void *absl_nullable block) {
  BlockOnPurpose("malloc's lock", [&] { __real_free(block); });
}
#pragma clang diagnostic pop

#endif  // __has_feature(realtime_sanitizer)

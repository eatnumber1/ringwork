// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/testonly/failing_calls.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cerrno>
#include <cstddef>

#include "absl/base/nullability.h"
#include "bedrock/testonly/wrapper_calls.h"

namespace co {
namespace {

using ::bedrock::WrapperCalls;
using ::bedrock::WrapperScope;

thread_local FailingCalls *absl_nullable t_calls = nullptr;

// Whether the call that comes is the one, and counts it.
bool Fails(WrapperCalls &calls) {
  if (t_calls == nullptr || !t_calls->Fails()) return false;
  calls.Fired();
  errno = t_calls->error();
  return true;
}

}  // namespace

FailingCalls::FailingCalls(size_t fail_at, int error)
    : fail_at_(fail_at), error_(error) {
  t_calls = this;
}
FailingCalls::~FailingCalls() { t_calls = nullptr; }

bool FailingCalls::Fails() { return !paused_ && count_++ == fail_at_; }

// The linker sends each call of the program itself here (-Wl,--wrap), and
// glibc's own is __real_. SQLite calls them by pointers to functions of glibc's
// types. Some of those here differ, in ways that the machine code does not have
// (a `const void *` for a `const char *`, no `...`), so UBSan must not compare
// them.
// NOLINTBEGIN(misc-use-internal-linkage): the linker resolves these names.

int RealOpen(const void *absl_nonnull path, int flags,
             mode_t mode) __asm__("__real_open64");
int WrappedOpen(const void *absl_nonnull path, int flags,
                mode_t mode) __asm__("__wrap_open64");
[[clang::no_sanitize("function")]] int WrappedOpen(
    const void *absl_nonnull path, int flags, mode_t mode) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_open64"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return -1;
  return RealOpen(path, flags, mode);
}

int RealStat(const void *absl_nonnull path,
             struct stat *absl_nonnull stat) __asm__("__real_stat64");
int WrappedStat(const void *absl_nonnull path,
                struct stat *absl_nonnull stat) __asm__("__wrap_stat64");
[[clang::no_sanitize("function")]] int WrappedStat(
    const void *absl_nonnull path, struct stat *absl_nonnull stat) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_stat64"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return -1;
  return RealStat(path, stat);
}

int RealFstat(int fd, struct stat *absl_nonnull stat) __asm__("__real_fstat64");
int WrappedFstat(int fd,
                 struct stat *absl_nonnull stat) __asm__("__wrap_fstat64");
int WrappedFstat(int fd, struct stat *absl_nonnull stat) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_fstat64"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return -1;
  return RealFstat(fd, stat);
}

int RealFaccessat(int directory, const void *absl_nonnull path, int mode,
                  int flags) __asm__("__real_faccessat");
int WrappedFaccessat(int directory, const void *absl_nonnull path, int mode,
                     int flags) __asm__("__wrap_faccessat");
int WrappedFaccessat(int directory, const void *absl_nonnull path, int mode,
                     int flags) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_faccessat"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return -1;
  return RealFaccessat(directory, path, mode, flags);
}

void *absl_nullable RealGetcwd(void *absl_nullable buffer,
                               size_t size) __asm__("__real_getcwd");
void *absl_nullable WrappedGetcwd(void *absl_nullable buffer,
                                  size_t size) __asm__("__wrap_getcwd");
[[clang::no_sanitize("function")]] void *absl_nullable WrappedGetcwd(
    void *absl_nullable buffer, size_t size) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_getcwd"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return nullptr;
  return RealGetcwd(buffer, size);
}

ssize_t RealRead(int fd, void *absl_nonnull data,
                 size_t size) __asm__("__real_read");
ssize_t WrappedRead(int fd, void *absl_nonnull data,
                    size_t size) __asm__("__wrap_read");
ssize_t WrappedRead(int fd, void *absl_nonnull data, size_t size) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_read"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return -1;
  return RealRead(fd, data, size);
}

ssize_t RealPreadvv2(int fd, const void *absl_nonnull parts, int count,
                     off_t offset, int flags) __asm__("__real_preadv64v2");
ssize_t WrappedPreadvv2(int fd, const void *absl_nonnull parts, int count,
                        off_t offset, int flags) __asm__("__wrap_preadv64v2");
ssize_t WrappedPreadvv2(int fd, const void *absl_nonnull parts, int count,
                        off_t offset, int flags) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_preadv64v2"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return -1;
  return RealPreadvv2(fd, parts, count, offset, flags);
}

ssize_t RealPwrite(int fd, const void *absl_nonnull data, size_t size,
                   off_t offset) __asm__("__real_pwrite64");
ssize_t WrappedPwrite(int fd, const void *absl_nonnull data, size_t size,
                      off_t offset) __asm__("__wrap_pwrite64");
ssize_t WrappedPwrite(int fd, const void *absl_nonnull data, size_t size,
                      off_t offset) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_pwrite64"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return -1;
  return RealPwrite(fd, data, size, offset);
}

int RealFtruncate(int fd, off_t size) __asm__("__real_ftruncate64");
int WrappedFtruncate(int fd, off_t size) __asm__("__wrap_ftruncate64");
int WrappedFtruncate(int fd, off_t size) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_ftruncate64"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return -1;
  return RealFtruncate(fd, size);
}

int RealFchmod(int fd, mode_t mode) __asm__("__real_fchmod");
int WrappedFchmod(int fd, mode_t mode) __asm__("__wrap_fchmod");
int WrappedFchmod(int fd, mode_t mode) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_fchmod"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return -1;
  return RealFchmod(fd, mode);
}

int RealFcntl(int fd, int command,
              void *absl_nullable argument) __asm__("__real_fcntl64");
int WrappedFcntl(int fd, int command,
                 void *absl_nullable argument) __asm__("__wrap_fcntl64");
[[clang::no_sanitize("function")]] int WrappedFcntl(
    int fd, int command, void *absl_nullable argument) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_fcntl64"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return -1;
  return RealFcntl(fd, command, argument);
}

void *absl_nonnull RealMmap(void *absl_nullable at, size_t size, int protection,
                            int flags, int fd,
                            off_t offset) __asm__("__real_mmap64");
void *absl_nonnull WrappedMmap(void *absl_nullable at, size_t size,
                               int protection, int flags, int fd,
                               off_t offset) __asm__("__wrap_mmap64");
void *absl_nonnull WrappedMmap(void *absl_nullable at, size_t size,
                               int protection, int flags, int fd,
                               off_t offset) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_mmap64"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return MAP_FAILED;
  return RealMmap(at, size, protection, flags, fd, offset);
}

int RealFallocate(int fd, int mode, off_t offset,
                  off_t size) __asm__("__real_fallocate64");
int WrappedFallocate(int fd, int mode, off_t offset,
                     off_t size) __asm__("__wrap_fallocate64");
int WrappedFallocate(int fd, int mode, off_t offset, off_t size) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_fallocate64"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return -1;
  return RealFallocate(fd, mode, offset, size);
}

int RealUnlink(const void *absl_nonnull path) __asm__("__real_unlink");
int WrappedUnlink(const void *absl_nonnull path) __asm__("__wrap_unlink");
[[clang::no_sanitize("function")]] int WrappedUnlink(
    const void *absl_nonnull path) {
  [[gnu::section("dcfs_wrappers"), gnu::used]] static constinit WrapperCalls
      calls asm("__dcfs_wrapper_calls_unlink"){WrapperScope::kSuite, ""};
  if (Fails(calls)) return -1;
  return RealUnlink(path);
}

// NOLINTEND(misc-use-internal-linkage)

}  // namespace co

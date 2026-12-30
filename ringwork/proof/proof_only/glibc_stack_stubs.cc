// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// glibc's functions that ringwork/stack_switch.cc calls, for crux-llvm, which
// has one stack and no registers. Each checks what it is given.
//
// A setjmp returns 0, or as if something had come back to it, which is what the
// other side of the switch does. So a run is of one side up to its longjmp,
// where it ends, or of one that is come back to. That glibc does this is not
// proved here; ringwork/stack_check.h looks at it as a program starts.
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/ucontext.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/proof/crucible.h"
#include "bedrock/proof/proved_test.h"
#include "bedrock/status.h"
#include "ringwork/proof/glibc_stack.h"
#include "ringwork/stack_switch.h"

namespace co {
namespace {

using ::bedrock::Check;
using ::bedrock::CrucibleAssume;
using ::bedrock::Either;

// The size of a page of x86-64.
constexpr size_t kPage = 4096;
// A guard of 64 KiB, and a stack of one page.
constexpr size_t kGuardPages = 16;
constexpr size_t kMostPages = kGuardPages + 1;
constexpr size_t kGuard = kGuardPages * kPage;

alignas(kPage) std::byte g_pages[kMostPages * kPage];

// This run is none of those that are proved.
void LeaveOut(bool condition) {
  CrucibleAssume(static_cast<uint8_t>(!condition), __FILE__, __LINE__);
}

// What the call does that comes with the next GoIn. The first one may wait, and
// another may begin meanwhile.
void Call() {
  Check(g_glibc_stack.on_stack, "a call runs on the stack");
  ++g_glibc_stack.calls;
  if (g_glibc_stack.calls > 1 || !Either("the call waits")) return;
  g_glibc_stack.waits = true;
  auto *stack = static_cast<StackSwitch *>(g_glibc_stack.argument);
  // Nothing looks into the wait.
  stack->GoOut(*static_cast<StackWait *>(g_glibc_stack.argument));
  Check(g_glibc_stack.wait_over, "a call goes on after its wait");
  g_glibc_stack.wait_over = false;
}

// Whether something comes back to this position. On the new stack that is a
// GoIn: after a Begin, or for the call that waits.
bool ComesBack() {
  if (!g_glibc_stack.on_stack) return Either("comes back to the thread");
  if (g_glibc_stack.waits && Either("the wait is over")) {
    g_glibc_stack.waits = false;
    g_glibc_stack.wait_over = true;
    return true;
  }
  int most = g_glibc_stack.waits ? 2 : 1;
  if (g_glibc_stack.begun >= most || !Either("comes back to the stack")) {
    return false;
  }
  ++g_glibc_stack.begun;
  static_cast<StackSwitch *>(g_glibc_stack.argument)->Begin(Call);
  return true;
}

}  // namespace

// NOLINTBEGIN(misc-use-internal-linkage): the linker resolves these names, as
// the C library's (the `__asm__` of each).
int64_t LibcSysconf(int name) __asm__("sysconf");
int64_t LibcSysconf(int name) {
  Check(name == _SC_PAGESIZE, "the size of a page is asked for");
  return kPage;
}

int LibcSetjmp(void *absl_nonnull position) __asm__("_setjmp");
int LibcSetjmp(void *absl_nonnull position) {
  (g_glibc_stack.on_stack ? g_glibc_stack.stack_position
                          : g_glibc_stack.thread_position) = position;
  if (!ComesBack()) return 0;
  ++g_glibc_stack.came_back;
  return 1;
}

void LibcLongjmp(const void *absl_nonnull position,
                 int value) __asm__("longjmp");
void LibcLongjmp(const void *absl_nonnull position, int value) {
  Check(position == (g_glibc_stack.on_stack ? g_glibc_stack.thread_position
                                            : g_glibc_stack.stack_position),
        "a jump to where the other side waits");
  Check((g_glibc_stack.on_stack ? g_glibc_stack.stack_position
                                : g_glibc_stack.thread_position) != nullptr,
        "this side can be come back to");
  Check(value != 0, "setjmp is to return no 0");
  Check(g_glibc_stack.calls == g_glibc_stack.begun, "each call runs once");
  Check(!g_glibc_stack.wait_over, "a call goes on once its wait is over");
  LeaveOut(true);
}

int LibcGetcontext(ucontext_t *absl_nonnull context) __asm__("getcontext");
int LibcGetcontext(ucontext_t *absl_nonnull context) {
  context->uc_link = context;
  g_glibc_stack.filled = context;
  return 0;
}

void LibcMakecontext(ucontext_t *absl_nonnull context,
                     void *absl_nonnull function, int count,
                     void *absl_nonnull argument) __asm__("makecontext");
void LibcMakecontext(ucontext_t *absl_nonnull context,
                     void *absl_nonnull function, int count,
                     void *absl_nonnull argument) {
  Check(context == g_glibc_stack.filled, "getcontext has filled it in");
  Check(g_glibc_stack.guarded && context->uc_stack.ss_sp == &g_pages[kGuard] &&
            context->uc_stack.ss_size == g_glibc_stack.size - kGuard,
        "the stack is what is above the guard");
  Check(context->uc_link == nullptr && count == 1,
        "a function that does not return, of one pointer");
  g_glibc_stack.argument = argument;
  g_glibc_stack.function = function;
  g_glibc_stack.made = context;
}

int LibcSetcontext(const ucontext_t *absl_nonnull context) __asm__(
    "setcontext");
int LibcSetcontext(const ucontext_t *absl_nonnull context) {
  Check(context == g_glibc_stack.made, "makecontext has made it");
  Check(g_glibc_stack.thread_position != nullptr,
        "the thread can be come back to");
  g_glibc_stack.on_stack = true;
  reinterpret_cast<void (*)(void *absl_nullable)>(g_glibc_stack.function)(
      g_glibc_stack.argument);
  Check(false, "the stack's function does not return");
  return -1;
}

// The system calls, which bedrock proves (bedrock/syscalls_proof).
absl::StatusOr<void *absl_nonnull>
SyscallsMmap(void *absl_nullable addr, size_t length, int prot, int flags, const bedrock::FileDescriptor &fd, off_t offset) __asm__(
    "_ZN7bedrock8syscalls4mmapEPvmii"
    "RKNS_14FileDescriptorEl");
absl::StatusOr<void *absl_nonnull> SyscallsMmap(
    void *absl_nullable addr, size_t length, int prot, int flags,
    const bedrock::FileDescriptor & /*fd*/, off_t offset) {
  Check(
      offset == 0 && (flags & MAP_ANONYMOUS) != 0 && (flags & MAP_PRIVATE) != 0,
      "memory of its own");
  bool is_guard = g_glibc_stack.memory != nullptr;
  if (is_guard) {
    Check(addr == g_glibc_stack.memory && (flags & MAP_FIXED) != 0 &&
              prot == PROT_NONE && length == kGuard,
          "a guard at the bottom of the stack");
  } else {
    Check(addr == nullptr && (flags & MAP_FIXED) == 0 &&
              prot == (PROT_READ | PROT_WRITE) && length <= sizeof g_pages,
          "a stack wherever there is room");
  }
  if (Either("mmap fails")) return bedrock::ErrnoToStatus(ENOMEM, "mmap");
  g_glibc_stack.memory = g_pages;
  if (is_guard) {
    g_glibc_stack.guarded = true;
  } else {
    g_glibc_stack.size = length;
  }
  return g_pages;
}

absl::Status SyscallsMunmap(void *absl_nonnull addr, size_t length) __asm__(
    "_ZN7bedrock8syscalls6munmapEPvm");
absl::Status SyscallsMunmap(void *absl_nonnull addr, size_t length) {
  Check(addr == g_glibc_stack.memory && length == g_glibc_stack.size,
        "the whole mapping is given back");
  g_glibc_stack.memory = nullptr;
  return absl::OkStatus();
}
// NOLINTEND(misc-use-internal-linkage)

}  // namespace co

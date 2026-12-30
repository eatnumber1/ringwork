// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// makecontext(3) makes the stack; then each switch is setjmp and longjmp, as in
// QEMU's coroutines: swapcontext(3) does the same with a system call for the
// signal mask, and takes 20 times as long. longjmp loads the registers that
// setjmp saved, whichever stack they are of. The function that it goes back
// into has not returned, as SwitchStacks waits in the middle on each stack. C++
// leaves a longjmp undefined that passes over a destructor (support.runtime).
// These pass over none, as each stack goes on where it was left.
//
// The address, leak and thread sanitizers are told of each switch.
#include "ringwork/stack_switch.h"

#include <sys/mman.h>
#include <sys/ucontext.h>
#include <ucontext.h>
#include <unistd.h>

#include <csetjmp>
#include <cstddef>
#include <memory>
#include <span>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/span_of.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#if __has_feature(address_sanitizer)
#include <sanitizer/common_interface_defs.h>
#include <sanitizer/lsan_interface.h>
#endif
#if __has_feature(thread_sanitizer)
#include <sanitizer/tsan_interface.h>
#endif

namespace co {

// longjmp(3), by its name in the library: with _FORTIFY_SOURCE the headers call
// another function, which ends the program when the jump is to another stack.
[[noreturn]] void JumpTo(std::jmp_buf position, int value) __asm__("longjmp");

void SwitchStacks(StackPosition &from, StackPosition &to) {
  // The top of the file says why this is setjmp.
  // NOLINTNEXTLINE(cert-err52-cpp,modernize-avoid-setjmp-longjmp)
  if (setjmp(from.registers) != 0) return;
#if __has_feature(thread_sanitizer)
  __tsan_switch_to_fiber(to.fiber, 0);
#endif
  JumpTo(to.registers, 1);
}

// The memory below a stack that ends the program: whole pages, of any size that
// Linux has here.
constexpr size_t kGuard = size_t{64} << 10;

absl::StatusOr<absl_nonnull std::unique_ptr<StackSwitch>> StackSwitch::Make(
    size_t bytes) {
  auto page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  size_t size = (bytes + page - 1) / page * page;
  constexpr int kFlags = MAP_PRIVATE | MAP_ANONYMOUS;
  bedrock::FileDescriptor none;
  ASSIGN_OR_RETURN(
      void *memory,
      bedrock::syscalls::mmap(nullptr, kGuard + size, PROT_READ | PROT_WRITE,
                              kFlags | MAP_STACK | MAP_NORESERVE, none, 0));
  // Unmaps it if the next call fails.
  std::unique_ptr<StackSwitch> made(new StackSwitch(
      bedrock::SpanOf(static_cast<std::byte *>(memory), kGuard + size),
      kGuard));
  RETURN_IF_ERROR(bedrock::syscalls::mmap(memory, kGuard, PROT_NONE,
                                          kFlags | MAP_FIXED, none, 0)
                      .status());
  made->Start();
  return made;
}

StackSwitch::StackSwitch(std::span<std::byte> memory, size_t guard)
    : memory_(memory), guard_(guard) {
#if __has_feature(address_sanitizer)
  // What only a waiting call points to is no leak.
  __lsan_register_root_region(bottom(), size());
#endif
#if __has_feature(thread_sanitizer)
  inside_.fiber = __tsan_create_fiber(0);
#endif
}

StackSwitch::~StackSwitch() {
#if __has_feature(thread_sanitizer)
  __tsan_destroy_fiber(inside_.fiber);
#endif
#if __has_feature(address_sanitizer)
  __lsan_unregister_root_region(bottom(), size());
#endif
  bedrock::LogIfFailed(
      bedrock::syscalls::munmap(memory_.data(), memory_.size()),
      "the memory of a stack");
}

StackWait *absl_nullable StackSwitch::GoIn() {
#if __has_feature(thread_sanitizer)
  outside_.fiber = __tsan_get_current_fiber();
#endif
#if __has_feature(address_sanitizer)
  void *fake_stack = nullptr;
  __sanitizer_start_switch_fiber(&fake_stack, bottom(), size());
#endif
  SwitchStacks(outside_, inside_);
#if __has_feature(address_sanitizer)
  __sanitizer_finish_switch_fiber(fake_stack, nullptr, nullptr);
#endif
  return wait_;
}

void StackSwitch::Leave(StackWait *absl_nullable wait) {
  wait_ = wait;
#if __has_feature(address_sanitizer)
  void *fake_stack = nullptr;
  __sanitizer_start_switch_fiber(&fake_stack, thread_bottom_, thread_size_);
#endif
  SwitchStacks(inside_, outside_);
#if __has_feature(address_sanitizer)
  __sanitizer_finish_switch_fiber(fake_stack, &thread_bottom_, &thread_size_);
#endif
}

void StackSwitch::Start() {
#if __has_feature(thread_sanitizer)
  outside_.fiber = __tsan_get_current_fiber();
#endif
#if __has_feature(address_sanitizer)
  void *fake_stack = nullptr;
  __sanitizer_start_switch_fiber(&fake_stack, bottom(), size());
#endif
  // As in SwitchStacks.
  // NOLINTNEXTLINE(cert-err52-cpp,modernize-avoid-setjmp-longjmp)
  if (setjmp(outside_.registers) == 0) Enter();
#if __has_feature(address_sanitizer)
  __sanitizer_finish_switch_fiber(fake_stack, nullptr, nullptr);
#endif
}

// Start goes on past this frame, so the address sanitizer must have marked
// nothing in it.
[[gnu::noinline, clang::no_sanitize("address")]] void StackSwitch::Enter() {
  ucontext_t context;
  getcontext(&context);
  context.uc_stack.ss_sp = bottom();
  context.uc_stack.ss_size = size();
  context.uc_link = nullptr;
  // makecontext takes any function, as one of no arguments, and ints for it; on
  // a 64-bit machine glibc hands on a pointer whole (makecontext(3)). Clang
  // warns of the cast unless it goes through a void *.
  // NOLINTNEXTLINE(bugprone-casting-through-void): so
  void *calls = reinterpret_cast<void *>(&Calls);
  makecontext(&context, reinterpret_cast<void (*)()>(calls), 1, this);
#if __has_feature(thread_sanitizer)
  __tsan_switch_to_fiber(inside_.fiber, 0);
#endif
  setcontext(&context);
  __builtin_trap();
}

void StackSwitch::Calls(StackSwitch *absl_nonnull self) {
#if __has_feature(address_sanitizer)
  __sanitizer_finish_switch_fiber(nullptr, &self->thread_bottom_,
                                  &self->thread_size_);
#endif
  while (true) {
    self->Leave(nullptr);
    self->begun_ = false;
    self->call_();
  }
}

void StackSwitch::GoOut(StackWait &wait) {
  Leave(&wait);
  RunOnTop();
}

[[gnu::noinline]] void StackSwitch::RunOnTop() {
  while (begun_) {
    begun_ = false;
    call_();
    Leave(nullptr);
  }
}

}  // namespace co

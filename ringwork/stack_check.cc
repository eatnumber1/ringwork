// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/stack_check.h"

#include <cstddef>
#include <cstdint>
#include <memory>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "bedrock/status.h"
#include "ringwork/co.h"
#include "ringwork/stack.h"
#include "ringwork/stack_switch.h"

#ifndef __x86_64__
#error "KeepsRegisters is written for x86-64 alone"
#endif

namespace co {

// KeepsRegisters.
__asm__(R"(
  .pushsection .text
  .globl co_keeps_registers
  .type co_keeps_registers, @function
co_keeps_registers:
  .cfi_startproc
  push %rbx
  .cfi_adjust_cfa_offset 8
  push %rbp
  .cfi_adjust_cfa_offset 8
  push %r12
  .cfi_adjust_cfa_offset 8
  push %r13
  .cfi_adjust_cfa_offset 8
  push %r14
  .cfi_adjust_cfa_offset 8
  push %r15
  .cfi_adjust_cfa_offset 8
  push %rdi
  .cfi_adjust_cfa_offset 8
  lea 1(%rdi), %rbx
  lea 2(%rdi), %rbp
  lea 3(%rdi), %r12
  lea 4(%rdi), %r13
  lea 5(%rdi), %r14
  lea 6(%rdi), %r15
  mov %rdx, %rdi
  call *%rsi
  pop %rax
  .cfi_adjust_cfa_offset -8
  sub %rax, %rbx
  sub %rax, %rbp
  sub %rax, %r12
  sub %rax, %r13
  sub %rax, %r14
  sub %rax, %r15
  xor $1, %rbx
  xor $2, %rbp
  xor $3, %r12
  xor $4, %r13
  xor $5, %r14
  xor $6, %r15
  or %rbp, %rbx
  or %r12, %rbx
  or %r13, %rbx
  or %r14, %rbx
  or %r15, %rbx
  mov $0, %ecx
  cmovne %rcx, %rax
  pop %r15
  .cfi_adjust_cfa_offset -8
  pop %r14
  .cfi_adjust_cfa_offset -8
  pop %r13
  .cfi_adjust_cfa_offset -8
  pop %r12
  .cfi_adjust_cfa_offset -8
  pop %rbp
  .cfi_adjust_cfa_offset -8
  pop %rbx
  .cfi_adjust_cfa_offset -8
  ret
  .cfi_endproc
  .size co_keeps_registers, . - co_keeps_registers
  .popsection
)");

namespace {

// More than the few frames of the check, also in a sanitizer's build.
constexpr size_t kBytes = size_t{64} * 1024;
// Chosen: two that differ in every byte.
constexpr uint64_t kThreadMark = 0x1122334455667788;
// Chosen: the other one.
constexpr uint64_t kStackMark = 0x99aabbccddeeff00;

class NoWait final : public StackWait {
 public:
  Co<Done> Do() override { co_return Done(); }
};

struct Sides {
  StackSwitch &stack;
  NoWait wait = {};
  uint64_t stack_mark = 0;
};

void GoIn(void *absl_nonnull argument) {
  Sides &sides = *static_cast<Sides *>(argument);
  (void)sides.stack.GoIn();
}

void GoOut(void *absl_nonnull argument) {
  Sides &sides = *static_cast<Sides *>(argument);
  sides.stack.GoOut(sides.wait);
}

// The call, which waits once.
void Call(Sides &sides) {
  sides.stack_mark =
      KeepsRegisters(kStackMark, reinterpret_cast<const void *>(GoOut), &sides);
}

}  // namespace

absl::Status CheckStackSwitch() {
  ASSIGN_OR_RETURN(std::unique_ptr<StackSwitch> stack,
                   StackSwitch::Make(kBytes));
  Sides sides = {.stack = *stack};
  auto call = [&] { Call(sides); };
  stack->Begin(call);
  // The first way in comes back from the call's wait, and the second from its
  // end.
  uint64_t first =
      KeepsRegisters(kThreadMark, reinterpret_cast<const void *>(GoIn), &sides);
  uint64_t second =
      KeepsRegisters(kThreadMark, reinterpret_cast<const void *>(GoIn), &sides);
  if (first == kThreadMark && second == kThreadMark &&
      sides.stack_mark == kStackMark) {
    return absl::OkStatus();
  }
  return bedrock::InternalErrorBuilder()
         << "This glibc's longjmp does not switch between stacks as co::Stack "
            "needs";
}

}  // namespace co

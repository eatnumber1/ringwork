// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_STACK_CHECK_H_
#define RINGWORK_STACK_CHECK_H_

#include <cstdint>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "ringwork/stack_switch.h"

namespace co {

// Whether a switch to `stack`, which has not run yet, and back keeps what it is
// to keep, with the glibc that this program runs with.
//
// The switch needs more of longjmp(3) than its manual says (stack_switch.cc),
// and a program that is linked dynamically meets versions of glibc that no test
// of it has seen. Internal if a register is lost. A worse glibc can also end
// the program here.
absl::Status CheckStackSwitch(StackSwitch &stack);

// The same for Stack::Make: the first `stack` of the program is tried, and that
// answer given for all. Any on which a call can wait is large enough.
absl::Status CheckStackSwitchOnce(StackSwitch &stack);

// What it looks with. Fills each register that a call must keep with a number
// made of `mark`, and calls the function at the address `call` with `argument`.
// Gives `mark`, from the stack, if all are the same after it, and else 0.
//
// In assembly, as C++ can't say what is in a register over a call.
uint64_t KeepsRegisters(
    uint64_t mark, const void *absl_nonnull call,
    void *absl_nonnull argument) __asm__("co_keeps_registers");

}  // namespace co

#endif  // RINGWORK_STACK_CHECK_H_

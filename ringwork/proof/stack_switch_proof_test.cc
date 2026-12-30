// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// That the switch of two stacks does what proof_only/stack_switch_stub.cc says:
// it goes on where the other side waits, and returns once something comes back;
// and a new stack waits first, and then runs each call once, one that is begun
// while another waits too. Each run is of one side. PROOFs, as gtest has the
// real stacks in ringwork/stack_test.cc.
//
// Not covered: glibc's own code (ringwork/stack_check.h), the lines that tell
// the sanitizers, a munmap that fails, which is only logged, and any size but 1
// byte. The runs have one call, and one on top of it: after either the stack
// waits as before.
#include <memory>

#include "absl/status/statusor.h"
#include "bedrock/proof/proved_test.h"
#include "gtest/gtest.h"
#include "ringwork/proof/glibc_stack.h"
#include "ringwork/stack_switch.h"

namespace co {
namespace {

PROOF(StackSwitchProofTest, GoesToTheOtherPosition) {
  g_glibc_stack = {};
  StackPosition from;
  StackPosition to;
  g_glibc_stack.stack_position = &to.registers;
  SwitchStacks(from, to);
  EXPECT_TRUE(g_glibc_stack.came_back == 1);
  EXPECT_TRUE(g_glibc_stack.thread_position == &from.registers);
  SOMETIMES(g_glibc_stack.came_back == 1);
}

PROOF(StackSwitchProofTest, TheStackRunsEachCallOnce) {
  g_glibc_stack = {};
  absl::StatusOr<std::unique_ptr<StackSwitch>> made = StackSwitch::Make(1);
  EXPECT_FALSE(g_glibc_stack.on_stack);
  EXPECT_TRUE(made.ok() == (g_glibc_stack.memory != nullptr));
  SOMETIMES(made.ok());
  SOMETIMES(!made.ok());
  if (made.ok()) *made = nullptr;
  EXPECT_TRUE(g_glibc_stack.memory == nullptr);
}

}  // namespace
}  // namespace co

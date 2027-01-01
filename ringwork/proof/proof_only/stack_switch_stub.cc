// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The switch between two stacks, on one: stack_steps.h. That the real one does
// the same is stack_switch_proof_test.cc's.
#include <cstddef>
#include <memory>
#include <span>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/proof/proved_test.h"
#include "ringwork/proof/stack_steps.h"
#include "ringwork/stack_check.h"
#include "ringwork/stack_switch.h"

namespace co {

namespace {
bool g_in_call = false;
}  // namespace

void SwitchStacks(StackPosition &from, StackPosition &to) {
  bedrock::Check(g_waiting_position == &to,
                 "a switch goes to where the other side waits");
  g_waiting_position = &from;
  g_in_call = !g_in_call;
  if (g_in_call) {
    StackProof::HasBegun(*g_one_stack);
    StackProof::CallOf(*g_one_stack);
    bedrock::Check(!g_in_call, "the call has gone out");
    return;
  }
  if (g_stack_coroutine == nullptr) return;
  if (!(*g_stack_coroutine)()) return;
  g_waiting_position = &to;
  g_in_call = true;
}

absl::StatusOr<absl_nonnull std::unique_ptr<StackSwitch>> StackSwitch::Make(
    size_t /*bytes*/) {
  std::unique_ptr<StackSwitch> made(new StackSwitch({}, 0));
  g_one_stack = made.get();
  g_waiting_position = &made->inside_;
  g_in_call = false;
  return made;
}

// stack_check_test.cc has the check, and a proof has no registers.
absl::Status CheckStackSwitchOnce(StackSwitch & /*stack*/) {
  return absl::OkStatus();
}

StackSwitch::~StackSwitch() {
  g_one_stack = nullptr;
  g_waiting_position = nullptr;
}

}  // namespace co

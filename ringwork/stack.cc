// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/stack.h"

#include <cstddef>
#include <memory>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "ringwork/co.h"
#include "ringwork/stack_check.h"
#include "ringwork/stack_switch.h"
#include "ringwork/stack_wait.h"

namespace co {

absl::StatusOr<absl_nonnull std::unique_ptr<Stack>> Stack::Make(size_t bytes) {
  ASSIGN_OR_RETURN(std::unique_ptr<StackSwitch> state,
                   StackSwitch::Make(bytes));
  RETURN_IF_ERROR(CheckStackSwitchOnce(*state));
  return std::unique_ptr<Stack>(new Stack(std::move(state)));
}

Stack::Stack(absl_nonnull std::unique_ptr<StackSwitch> state)
    : switch_(std::move(state)) {}

Co<absl::Status> Stack::Run(absl::FunctionRef<void()> call) {
  switch_->Begin(call);
  while (StackWait *wait = switch_->GoIn()) co_await wait->Do();
  co_return absl::OkStatus();
}

}  // namespace co

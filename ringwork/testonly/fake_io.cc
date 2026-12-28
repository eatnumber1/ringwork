// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/testonly/fake_io.h"

#include <algorithm>
#include <cstddef>
#include <optional>

#include "absl/log/check.h"
#include "ringwork/io.h"

namespace co {

std::optional<int> FakeIo::Submit(Operation &operation) {
  if (at_once_) return operation.Call();
  in_flight_.push_back({.operation = &operation});
  return std::nullopt;
}

void FakeIo::Cancel(Operation &operation) {
  auto entry =
      std::ranges::find(in_flight_, &operation,
                        [](const Entry &waits) { return waits.operation; });
  CHECK(entry != in_flight_.end());
  entry->cancelled = true;
}

Operation &FakeIo::Take(size_t index) {
  Operation &operation = *in_flight_.at(index).operation;
  in_flight_.erase(in_flight_.begin() + static_cast<ptrdiff_t>(index));
  return operation;
}

void FakeIo::Finish(size_t index) {
  Operation &operation = Take(index);
  operation.Finish(operation.Call());
}

void FakeIo::FinishWith(size_t index, int result) {
  Take(index).Finish(result);
}

}  // namespace co

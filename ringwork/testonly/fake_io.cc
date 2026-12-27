// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/testonly/fake_io.h"

#include <cstddef>
#include <optional>

#include "ringwork/io.h"

namespace ringwork {

std::optional<int> FakeIo::Submit(Operation &operation) {
  if (at_once_) return operation.Call();
  in_flight_.push_back({.operation = &operation});
  return std::nullopt;
}

void FakeIo::Cancel(Operation &operation) {
  for (Entry &entry : in_flight_) {
    if (entry.operation == &operation) entry.cancelled = true;
  }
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

}  // namespace ringwork

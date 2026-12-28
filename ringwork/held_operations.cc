// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/held_operations.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <optional>

#include "ringwork/io.h"

namespace co {

void HeldOperations::Add(const HeldOperation &held) { list_.push_back(held); }

bool HeldOperations::Cancel(const Operation &operation) {
  for (HeldOperation &held : list_) {
    if (&held.operation != &operation) continue;
    if (!held.answer.has_value()) held.answer = -ECANCELED;
    return true;
  }
  return false;
}

size_t HeldOperations::answered() const {
  return static_cast<size_t>(std::ranges::count_if(
      list_,
      [](const HeldOperation &held) { return held.answer.has_value(); }));
}

std::optional<AnsweredOperation> HeldOperations::TakeAnswered() {
  for (auto place = list_.begin(); place != list_.end(); ++place) {
    if (!place->answer.has_value()) continue;
    AnsweredOperation taken = {.operation = place->operation,
                               .answer = *place->answer};
    list_.erase(place);
    return taken;
  }
  return std::nullopt;
}

}  // namespace co

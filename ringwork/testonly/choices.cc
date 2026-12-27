// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/testonly/choices.h"

#include <cstddef>

namespace ringwork {

size_t Choices::Pick(size_t count) {
  if (made_ == choices_.size())
    choices_.push_back({.picked = 0, .count = count});
  return choices_.at(made_++).picked;
}

bool Choices::Next() {
  made_ = 0;
  while (!choices_.empty()) {
    Choice &last = choices_.back();
    if (++last.picked < last.count) return true;
    choices_.pop_back();
  }
  return false;
}

}  // namespace ringwork

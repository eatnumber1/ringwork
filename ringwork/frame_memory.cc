// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/frame_memory.h"

#include <utility>

#include "absl/base/nullability.h"

namespace co {

FrameMemory::~FrameMemory() {
  of_thread_ = nullptr;
  for (Free *absl_nullable &first : free_) {
    while (first != nullptr) {
      ::operator delete(std::exchange(first, first->next));
    }
  }
}

}  // namespace co

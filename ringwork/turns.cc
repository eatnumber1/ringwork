// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/turns.h"

#include <coroutine>
#include <utility>

#include "absl/base/nullability.h"
#include "ringwork/run_coroutine.h"

namespace co {

void Turns::Run(std::coroutine_handle<> coroutine) {
  bool outermost = !std::exchange(running_, true);
  if (outermost) left_ = kHandovers;
  RunCoroutine(coroutine);
  if (outermost) running_ = false;
}

void Turns::Add(std::coroutine_handle<> next, PutOff &place) {
  place = {.coroutine = next};
  (last_ == nullptr ? first_ : last_->next) = &place;
  last_ = &place;
}

void Turns::RunPutOff() {
  last_ = nullptr;
  PutOff *absl_nullable put_off = std::exchange(first_, nullptr);
  while (put_off != nullptr) {
    // Read now: the place may be gone, or used again, once it runs.
    PutOff now = *put_off;
    put_off = now.next;
    Run(now.coroutine);
  }
}

}  // namespace co

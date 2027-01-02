// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/mutex.h"

#include <cerrno>
#include <deque>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/blocking.h"
#include "bedrock/status.h"
#include "ringwork/co.h"
#include "ringwork/event.h"
#include "ringwork/status_macros.h"

namespace co {
namespace {

constexpr char kWhy[] = "mutex_ is held for a few instructions";

}  // namespace

Co<absl::StatusOr<Mutex::Held>> Mutex::Lock() {
  if (co_await IsCancelled()) {
    co_return bedrock::ErrnoToStatus(ECANCELED, "The request is cancelled");
  }
  Event turn;
  if (TakeOrQueue(turn)) co_return Held(*this);
  absl::Status waited = co_await turn.Wait();
  bool gave_up = LeaveQueue(turn);
  if (waited.ok()) co_return Held(*this);
  // Cancelled, and perhaps given the lock all the same.
  if (!gave_up) Unlock();
  co_return waited;
}

bool Mutex::TakeOrQueue(Event &turn) {
  return bedrock::BlockOnPurpose(kWhy, [&] {
    absl::MutexLock lock(mutex_);
    if (!held_) {
      held_ = true;
      return true;
    }
    waiting_.push_back(&turn);
    return false;
  });
}

bool Mutex::LeaveQueue(const Event &turn) {
  return bedrock::BlockOnPurpose(kWhy, [&] {
    absl::MutexLock lock(mutex_);
    return std::erase(waiting_, &turn) > 0;
  });
}

void Mutex::Unlock() {
  bedrock::BlockOnPurpose(kWhy, [&] {
    absl::MutexLock lock(mutex_);
    if (waiting_.empty()) {
      held_ = false;
      return;
    }
    // Under the lock, so that LeaveQueue waits for the end of Set.
    waiting_.front()->Set();
    waiting_.pop_front();
  });
}

Co<absl::Status> MutexLock::Lock() {
  CO_ASSIGN_OR_RETURN(Mutex::Held held, co_await mutex_.Lock());
  held_.emplace(std::move(held));
  co_return absl::OkStatus();
}

}  // namespace co

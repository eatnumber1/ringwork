// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/event.h"

#include <cerrno>
#include <optional>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "bedrock/blocking.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"

namespace co {
namespace {

constexpr char kWhy[] =
    "locks that are held only to link operations, and to wake their threads";

}  // namespace

class Event::WaitIo final : public Io {
 public:
  WaitIo(Event &event, Inbox &inbox) : event_(event), inbox_(inbox) {}

  std::optional<int> Submit(Operation &operation) override;
  void Cancel(Operation &operation) override;
  Inbox &inbox() override { return inbox_; }

 private:
  Event &event_;
  Inbox &inbox_;
};

std::optional<int> Event::WaitIo::Submit(Operation &operation) {
  if (event_.Add(operation, inbox_)) return std::nullopt;
  return 0;
}

void Event::WaitIo::Cancel(Operation &operation) { event_.Cancel(operation); }

void Event::Set() {
  bedrock::BlockOnPurpose(kWhy, [&] {
    absl::MutexLock lock(mutex_);
    set_ = true;
    // Under the lock, because Cancel looks at the same links.
    while (Operation *operation = waiting_.Take()) {
      operation->in_pool.inbox->Answer(*operation, 0);
    }
  });
}

bool Event::Add(Operation &operation, Inbox &inbox) {
  return bedrock::BlockOnPurpose(kWhy, [&] {
    absl::MutexLock lock(mutex_);
    if (set_) return false;
    operation.in_pool.inbox = &inbox;
    waiting_.Add(operation);
    return true;
  });
}

void Event::Cancel(Operation &operation) {
  bedrock::BlockOnPurpose(kWhy, [&] {
    absl::MutexLock lock(mutex_);
    // Otherwise Set has answered it.
    if (waiting_.Withdraw(operation)) {
      operation.in_pool.inbox->Answer(operation, -ECANCELED);
    }
  });
}

Co<absl::Status> Event::Wait() {
  WaitIo io(*this, co_await internal::RequestInbox());
  // Never called: Set answers.
  absl::StatusOr<int> waited = co_await Blocking(io, [] { return 0; });
  co_return waited.status();
}

}  // namespace co

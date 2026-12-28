// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/sequence.h"

#include <cerrno>
#include <cstdint>
#include <optional>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/blocking.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"

namespace co {
namespace {

// Inbox::Answer has a lock and a wake.
void AnswerFromCoroutine(Operation &operation, int result) {
  bedrock::BlockOnPurpose(
      "a lock that is held only to link operations, and to wake their thread",
      [&] { operation.in_pool.inbox->Answer(operation, result); });
}

}  // namespace

// Has one operation wait for its turn.
class Sequence::WaitIo final : public Io {
 public:
  WaitIo(Sequence &sequence, uint64_t turn, Inbox &inbox)
      : sequence_(sequence), turn_(turn), inbox_(inbox) {}

  std::optional<int> Submit(Operation &operation) override;
  void Cancel(Operation &operation) override;
  Inbox &inbox() override { return inbox_; }

 private:
  Sequence &sequence_;
  const uint64_t turn_;
  Inbox &inbox_;
};

std::optional<int> Sequence::WaitIo::Submit(Operation &operation) {
  if (turn_ <= sequence_.turn_) return 0;
  operation.in_pool.inbox = &inbox_;
  Operation *absl_nullable &waits = sequence_.waiting_[turn_];
  if (waits != nullptr) return -EINVAL;
  waits = &operation;
  return std::nullopt;
}

void Sequence::WaitIo::Cancel(Operation &operation) {
  // Otherwise Pass has answered it.
  if (sequence_.waiting_.Take(turn_).has_value()) {
    AnswerFromCoroutine(operation, -ECANCELED);
  }
}

Co<absl::Status> Sequence::Wait(uint64_t turn) {
  WaitIo io(*this, turn, co_await internal::RequestInbox());
  // Never called: Pass answers.
  absl::StatusOr<int> waited = co_await Blocking(io, [] { return 0; });
  co_return waited.status();
}

void Sequence::Pass() {
  ++turn_;
  std::optional<Operation *absl_nullable> next = waiting_.Take(turn_);
  if (next.has_value()) AnswerFromCoroutine(**next, 0);
}

}  // namespace co

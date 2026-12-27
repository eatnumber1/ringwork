// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/ring.h"

#include <liburing.h>
#include <poll.h>

#include <cerrno>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd_raw.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "ringwork/io.h"

namespace co {

absl::StatusOr<std::unique_ptr<Ring>> Ring::Create(
    unsigned entries, Io &blocking, const bedrock::FileDescriptor &wake,
    absl::AnyInvocable<void()> on_wake) {
  std::unique_ptr<Ring> ring(new Ring(blocking, wake, std::move(on_wake)));
  // DEFER_TASKRUN: completions are handled when RunOnce waits, and do not
  // interrupt the thread. SUBMIT_ALL: a bad entry does not hold up the others.
  io_uring made;
  const int error = io_uring_queue_init(
      entries, &made,
      IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
          IORING_SETUP_SUBMIT_ALL | IORING_SETUP_SQE128);
  if (error < 0) return bedrock::ErrnoToStatus(-error, "io_uring_queue_init");
  ring->ring_ = made;
  ring->known_.reset(io_uring_get_probe_ring(&*ring->ring_));
  if (ring->known_ == nullptr) {
    return absl::UnavailableError("The kernel does not say what its ring does");
  }
  ring->WatchWake();
  return ring;
}

Ring::~Ring() {
  if (ring_.has_value()) io_uring_queue_exit(&*ring_);
}

std::optional<RingEntry> Ring::EntryFor(const Operation &operation) const {
  std::optional<RingEntry> entry = operation.Entry();
  if (!entry.has_value() ||
      io_uring_opcode_supported(known_.get(), entry->sqe.opcode) == 0) {
    return std::nullopt;
  }
  io_uring_sqe_set_data(&entry->sqe, const_cast<Operation *>(&operation));
  return entry;
}

std::optional<int> Ring::Submit(Operation &operation) {
  const std::optional<RingEntry> entry = EntryFor(operation);
  if (!entry.has_value()) return blocking_.Submit(operation);
  waiting_.push_back(*entry);
  return std::nullopt;
}

void Ring::Cancel(Operation &operation) {
  if (!EntryFor(operation).has_value()) return blocking_.Cancel(operation);
  RingEntry entry = {};
  io_uring_prep_cancel(&entry.sqe, &operation, 0);
  // It has no operation to finish.
  io_uring_sqe_set_data(&entry.sqe, nullptr);
  waiting_.push_back(entry);
}

void Ring::WatchWake() {
  RingEntry entry = {};
  io_uring_prep_poll_add(&entry.sqe, bedrock::FdAccess::Get(wake_), POLLIN);
  io_uring_sqe_set_data(&entry.sqe, this);
  waiting_.push_back(entry);
}

void Ring::FillRing() {
  while (!waiting_.empty()) {
    io_uring_sqe *entry = io_uring_get_sqe(&*ring_);
    if (entry == nullptr) return;
    // The ring gives the first half of one of its 128-byte entries.
    *reinterpret_cast<RingEntry *>(entry) = waiting_.front();
    waiting_.pop_front();
  }
}

absl::Status Ring::RunOnce() {
  FillRing();
  while (!waiting_.empty()) {
    const int submitted = io_uring_submit(&*ring_);
    if (submitted < 0) {
      return bedrock::ErrnoToStatus(-submitted, "io_uring_submit");
    }
    FillRing();
  }
  const int submitted = io_uring_submit_and_wait(&*ring_, 1);
  if (submitted < 0 && submitted != -EINTR) {
    return bedrock::ErrnoToStatus(-submitted, "io_uring_submit_and_wait");
  }
  io_uring_cqe *completion = nullptr;
  while (io_uring_peek_cqe(&*ring_, &completion) == 0) {
    void *const data = io_uring_cqe_get_data(completion);
    const int result = completion->res;
    const bool more = (completion->flags & IORING_CQE_F_MORE) != 0;
    // First, because a coroutine may start or end anything.
    io_uring_cqe_seen(&*ring_, completion);
    if (data == this) {
      // Cleared before the call, so that a write during it wakes this again.
      const absl::StatusOr<uint64_t> written =
          bedrock::syscalls::eventfd_read(wake_);
      if (!written.ok()) return written.status();
      WatchWake();
      on_wake_();
    } else if (data != nullptr) {
      auto &operation = *static_cast<Operation *>(data);
      if (more) {
        operation.AnswerEarly(result);
      } else {
        operation.Finish(result);
      }
    }
  }
  return absl::OkStatus();
}

}  // namespace co

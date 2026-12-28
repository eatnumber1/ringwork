// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/ring.h"

#include <liburing.h>
#include <liburing/io_uring.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <sys/types.h>

#include <cerrno>
#include <cstddef>
#include <memory>
#include <optional>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "ringwork/io.h"

namespace co {

absl::StatusOr<std::unique_ptr<Ring>> Ring::Create(
    unsigned entries, Io &blocking, const bedrock::FileDescriptor &wake,
    absl::AnyInvocable<void()> on_wake) {
  // DEFER_TASKRUN: completions are handled when RunOnce waits, and do not
  // interrupt the thread. SUBMIT_ALL: a bad entry does not hold up the others.
  // NO_MMAP: the memory that the ring shares with the kernel is ours, and no
  // mapping of the ring's file. Such a mapping would keep the ring, and with it
  // a FUSE connection whose commands are on it, after a kill of this process
  // for as long as any task still has its memory.
  io_uring_params params = {};
  params.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
                 IORING_SETUP_SUBMIT_ALL | IORING_SETUP_SQE128 |
                 IORING_SETUP_NO_MMAP;
  ssize_t size = io_uring_memory_size_params(entries, &params);
  if (size < 0) {
    return bedrock::ErrnoToStatus(static_cast<int>(-size),
                                  "io_uring_memory_size_params");
  }
  auto length = static_cast<size_t>(size);
  ASSIGN_OR_RETURN(
      void *absl_nonnull mapped,
      bedrock::syscalls::mmap(nullptr, length, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS,
                              bedrock::FileDescriptor(), 0));
  Memory memory(mapped, {.size = length});
  io_uring made = {};
  int error =
      io_uring_queue_init_mem(entries, &made, &params, memory.get(), length);
  if (error < 0) {
    return bedrock::ErrnoToStatus(-error, "io_uring_queue_init_mem");
  }
  std::unique_ptr<Ring> ring(
      new Ring(std::move(memory), made, blocking, wake, std::move(on_wake)));
  ring->known_.reset(io_uring_get_probe_ring(&ring->ring_));
  if (ring->known_ == nullptr) {
    return bedrock::UnimplementedErrorBuilder()
           << "The kernel does not say what its ring does";
  }
  // Saves a look-up of the ring's descriptor in each system call. Without it
  // the ring does the same, so a failure is no matter.
  io_uring_register_ring_fd(&ring->ring_);
  ring->WatchWake();
  return ring;
}

void Ring::Unmap::operator()(void *absl_nonnull memory) const {
  bedrock::LogIfFailed(bedrock::syscalls::munmap(memory, size),
                       "the memory of a ring");
}

absl::Status Ring::RegisterFile(const bedrock::FileDescriptor &fd) {
  RingEntry entry = {};
  entry.SetFd(fd);
  int number = entry.sqe.fd;
  if (int error = io_uring_register_files(&ring_, &number, 1); error < 0) {
    return bedrock::ErrnoToStatus(-error, "io_uring_register_files");
  }
  registered_ = number;
  return absl::OkStatus();
}

Ring::~Ring() { io_uring_queue_exit(&ring_); }

std::optional<RingEntry> Ring::EntryFor(const Operation &operation) const {
  std::optional<RingEntry> entry = operation.Entry();
  if (!entry.has_value() ||
      io_uring_opcode_supported(known_.get(), entry->sqe.opcode) == 0) {
    return std::nullopt;
  }
  // Not for the others: those that take a directory's descriptor refuse a
  // registered one with EBADF (io_uring/openclose.c:__io_openat_prep, Linux
  // v6.18).
  if (entry->sqe.opcode == IORING_OP_URING_CMD &&
      registered_ == entry->sqe.fd) {
    // Its place among the registered files.
    entry->sqe.fd = 0;
    entry->sqe.flags |= IOSQE_FIXED_FILE;
  }
  io_uring_sqe_set_data(&entry->sqe, const_cast<Operation *>(&operation));
  return entry;
}

std::optional<int> Ring::Submit(Operation &operation) {
  std::optional<RingEntry> entry = EntryFor(operation);
  if (!entry.has_value()) return blocking_.Submit(operation);
  waiting_.push_back(*entry);
  return std::nullopt;
}

void Ring::Cancel(Operation &operation) {
  if (!EntryFor(operation).has_value()) {
    blocking_.Cancel(operation);
    return;
  }
  RingEntry entry = {};
  io_uring_prep_cancel(&entry.sqe, &operation, 0);
  // It has no operation to finish.
  io_uring_sqe_set_data(&entry.sqe, nullptr);
  waiting_.push_back(entry);
}

void Ring::WatchWake() {
  RingEntry entry = {};
  io_uring_prep_poll_add(&entry.sqe, -1, POLLIN);
  entry.SetFd(wake_);
  io_uring_sqe_set_data(&entry.sqe, this);
  waiting_.push_back(entry);
}

void Ring::FillRing() {
  while (!waiting_.empty()) {
    io_uring_sqe *entry = io_uring_get_sqe(&ring_);
    if (entry == nullptr) return;
    // The ring gives the first half of one of its 128-byte entries.
    *reinterpret_cast<RingEntry *>(entry) = waiting_.front();
    waiting_.pop_front();
  }
}

absl::Status Ring::SubmitAndWait() {
  FillRing();
  while (!waiting_.empty()) {
    int submitted = io_uring_submit(&ring_);
    if (submitted < 0) {
      return bedrock::ErrnoToStatus(-submitted, "io_uring_submit");
    }
    FillRing();
  }
  // With a coroutine put off it only looks.
  int submitted = turns().any_put_off()
                      ? io_uring_submit_and_get_events(&ring_)
                      : io_uring_submit_and_wait(&ring_, 1);
  if (submitted < 0 && submitted != -EINTR) {
    return bedrock::ErrnoToStatus(-submitted, "io_uring_submit_and_wait");
  }
  return absl::OkStatus();
}

absl::Status Ring::Handle(const io_uring_cqe &completion) {
  void *data = io_uring_cqe_get_data(&completion);
  if (data == this) {
    // Cleared before the call, so that a write during it wakes this again.
    RETURN_IF_ERROR(bedrock::syscalls::eventfd_read(wake_).status());
    WatchWake();
    on_wake_();
  } else if (data != nullptr) {
    auto &operation = *static_cast<Operation *>(data);
    if ((completion.flags & IORING_CQE_F_MORE) != 0) {
      operation.AnswerEarly(completion.res);
    } else {
      operation.Finish(completion.res);
    }
  }
  return absl::OkStatus();
}

absl::Status Ring::RunOnce() {
  RETURN_IF_ERROR(SubmitAndWait());
  io_uring_cqe *next = nullptr;
  while (io_uring_peek_cqe(&ring_, &next) == 0) {
    io_uring_cqe completion = *next;
    // First, because a coroutine may start or end anything.
    io_uring_cqe_seen(&ring_, next);
    RETURN_IF_ERROR(Handle(completion));
  }
  turns().RunPutOff();
  return absl::OkStatus();
}

}  // namespace co

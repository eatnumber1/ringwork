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

#include "absl/base/attributes.h"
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
namespace {

RingEntry CancellationOf(Operation &operation) {
  RingEntry entry = {};
  io_uring_prep_cancel(&entry.sqe, &operation, 0);
  // It has no operation to finish.
  io_uring_sqe_set_data(&entry.sqe, nullptr);
  return entry;
}

}  // namespace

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

absl::Status Ring::MakeBufferTable(unsigned places) {
  if (int error = io_uring_register_buffers_sparse(&ring_, places); error < 0) {
    return bedrock::ErrnoToStatus(-error, "io_uring_register_buffers_sparse");
  }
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

ABSL_ATTRIBUTE_NOINLINE std::optional<int> Ring::SubmitElsewhere(
    Operation &operation) {
  return blocking_.Submit(operation);
}

RingEntry *absl_nullable Ring::NextEntry() {
  // The ring gives the first half of one of its 128-byte entries.
  return reinterpret_cast<RingEntry *>(io_uring_get_sqe(&ring_));
}

std::optional<int> Ring::Submit(Operation &operation) {
  std::optional<RingEntry> entry = EntryFor(operation);
  if (!entry.has_value()) return SubmitElsewhere(operation);
  operation.in_ring.taken = true;
  RingEntry *room = waiting_.empty() ? NextEntry() : nullptr;
  if (room != nullptr) {
    *room = *entry;
    operation.in_ring.given = true;
  } else {
    waiting_.Add(operation);
  }
  return std::nullopt;
}

void Ring::Cancel(Operation &operation) {
  if (!operation.in_ring.taken) {
    blocking_.Cancel(operation);
    return;
  }
  if (operation.in_ring.answered) return;
  operation.in_ring.cancelled = true;
  // FillRing starts it first.
  if (!operation.in_ring.given) return;
  RingEntry *room = waiting_.empty() ? NextEntry() : nullptr;
  if (room != nullptr) {
    *room = CancellationOf(operation);
  } else {
    waiting_.Add(operation);
  }
}

void Ring::FillRing() {
  while (watch_wake_ || !waiting_.empty()) {
    RingEntry *room = NextEntry();
    if (room == nullptr) return;
    if (watch_wake_) {
      *room = {};
      io_uring_prep_poll_add(&room->sqe, -1, POLLIN);
      room->SetFd(wake_);
      io_uring_sqe_set_data(&room->sqe, this);
      watch_wake_ = false;
    } else if (Operation *operation = waiting_.Take();
               operation->in_ring.given) {
      *room = CancellationOf(*operation);
    } else {
      // It had an entry in Submit.
      *room = EntryFor(*operation).value_or(RingEntry());
      operation->in_ring.given = true;
      if (operation->in_ring.cancelled) waiting_.Add(*operation);
    }
  }
}

absl::Status Ring::SubmitAnd(Then then) {
  FillRing();
  while (watch_wake_ || !waiting_.empty()) {
    int submitted = io_uring_submit(&ring_);
    if (submitted < 0) {
      return bedrock::ErrnoToStatus(-submitted, "io_uring_submit");
    }
    FillRing();
  }
  int submitted = then == Then::kLook ? io_uring_submit_and_get_events(&ring_)
                                      : io_uring_submit_and_wait(&ring_, 1);
  if (submitted < 0 && submitted != -EINTR) {
    return bedrock::ErrnoToStatus(-submitted, "io_uring_submit_and_wait");
  }
  return absl::OkStatus();
}

absl::Status Ring::OnWake() {
  // Cleared before the call, so that a write during it wakes this again.
  RETURN_IF_ERROR(bedrock::syscalls::eventfd_read(wake_).status());
  watch_wake_ = true;
  on_wake_();
  return absl::OkStatus();
}

void Ring::Answer(const io_uring_cqe &completion) {
  void *data = io_uring_cqe_get_data(&completion);
  if (data == nullptr) return;
  auto &operation = *static_cast<Operation *>(data);
  if ((completion.flags & IORING_CQE_F_MORE) != 0) {
    operation.AnswerEarly(completion.res);
  } else {
    waiting_.Withdraw(operation);
    operation.Finish(completion.res);
  }
}

bool Ring::Keep(const io_uring_cqe &completion) {
  void *data = io_uring_cqe_get_data(&completion);
  if (data == this) {
    woken_ = true;
    return true;
  }
  if (data == nullptr || (completion.flags & IORING_CQE_F_MORE) != 0) {
    return false;
  }
  auto &operation = *static_cast<Operation *>(data);
  if (operation.has_function()) return false;
  waiting_.Withdraw(operation);
  operation.in_ring.answered = true;
  operation.in_pool.result = completion.res;
  kept_.Add(operation);
  return true;
}

absl::Status Ring::RunOnce() {
  // With a coroutine put off, or an answer kept for one, it only looks.
  bool has_more = turns().any_put_off() || woken_ || !kept_.empty();
  RETURN_IF_ERROR(SubmitAnd(has_more ? Then::kLook : Then::kWait));
  if (std::exchange(woken_, false)) RETURN_IF_ERROR(OnWake());
  while (Operation *kept = kept_.Take()) kept->Finish(kept->in_pool.result);
  io_uring_cqe *next = nullptr;
  while (io_uring_peek_cqe(&ring_, &next) == 0) {
    io_uring_cqe completion = *next;
    // First, because a coroutine may start or end anything.
    io_uring_cqe_seen(&ring_, next);
    if (io_uring_cqe_get_data(&completion) == this) {
      RETURN_IF_ERROR(OnWake());
    } else {
      Answer(completion);
    }
  }
  turns().RunPutOff();
  return absl::OkStatus();
}

absl::Status Ring::FinishFunctions() {
  RETURN_IF_ERROR(SubmitAnd(Then::kLook));
  // It takes them all: the kernel keeps what the ring has no room for, and
  // gives it only once there is some (io_uring/io_uring.c:
  // __io_cqring_overflow_flush, Linux v6.18).
  io_uring_cqe *next = nullptr;
  while (io_uring_peek_cqe(&ring_, &next) == 0) {
    io_uring_cqe completion = *next;
    // First, as in RunOnce.
    io_uring_cqe_seen(&ring_, next);
    if (!Keep(completion)) Answer(completion);
  }
  return absl::OkStatus();
}

}  // namespace co

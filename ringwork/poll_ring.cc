// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/poll_ring.h"

#include <bits/types/struct_iovec.h>
#include <fcntl.h>
#include <liburing/io_uring.h>
#include <linux/fs.h>
#include <linux/stat.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "bedrock/blocking.h"
#include "bedrock/fd.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "ringwork/held_operations.h"
#include "ringwork/io.h"

namespace co {
namespace {

// Whether poll(2) says when a read or a write of `fd` would wait. It calls a
// regular file always ready, and that one may wait for its disk. A descriptor
// that is not open for the transfer may never be ready.
absl::StatusOr<bool> IsPolled(const bedrock::FileDescriptor &fd, bool reads) {
  ASSIGN_OR_RETURN(int flags, bedrock::syscalls::fcntl<F_GETFL>(fd));
  if ((flags & O_ACCMODE) == (reads ? O_WRONLY : O_RDONLY)) return false;
  ASSIGN_OR_RETURN(struct statx found,
                   bedrock::syscalls::statx(
                       fd, "", AT_EMPTY_PATH | AT_STATX_DONT_SYNC, STATX_TYPE));
  mode_t type = found.stx_mode & S_IFMT;
  // 0 is that of an eventfd and its like.
  return type == S_IFIFO || type == S_IFSOCK || type == S_IFCHR || type == 0;
}

// How often an operation may find nothing though its descriptor is ready.
// If it is still ready then, no other reader came first: a datagram socket
// after SHUT_RD, and one with an entry in its error queue, are ready for good.
constexpr int kMostInVain = 16;

// The events to wait for. Empty if the operation is not for a PollRing.
absl::StatusOr<std::optional<int16_t>> EventsOf(const RingEntry &entry) {
  const io_uring_sqe &sqe = entry.sqe;
  // poll(2) ignores such a descriptor, and would wait for ever.
  if (sqe.fd < 0) return std::nullopt;
  // Neither has a flag that TryNow would have to know.
  if (sqe.flags != 0 || sqe.ioprio != 0) return std::nullopt;
  if (sqe.opcode == IORING_OP_POLL_ADD) {
    bool answers_once = sqe.len == 0;
    if (!answers_once) return std::nullopt;
    return static_cast<int16_t>(sqe.poll32_events);
  }
  bool reads = sqe.opcode == IORING_OP_READ;
  if (!reads && sqe.opcode != IORING_OP_WRITE) return std::nullopt;
  if (sqe.rw_flags != 0) return std::nullopt;
  bedrock::BorrowedFd fd(sqe.fd);
  ASSIGN_OR_RETURN(
      bool polled,
      bedrock::BlockOnPurpose(
          "the kind of an open file is in memory, and DONT_SYNC asks no server",
          [&] { return IsPolled(fd.get(), reads); }));
  if (!polled) return std::nullopt;
  return reads ? POLLIN : POLLOUT;
}

// The read or the write of `sqe` at `offset`, as far as it goes without a wait.
absl::StatusOr<size_t> TransferAt(const io_uring_sqe &sqe, off_t offset) {
  bedrock::BorrowedFd fd(sqe.fd);
  iovec part = {
      // The entry has the address as a number.
      // NOLINTNEXTLINE(performance-no-int-to-ptr)
      .iov_base = reinterpret_cast<void *>(static_cast<uintptr_t>(sqe.addr)),
      .iov_len = sqe.len};
  std::span<const iovec> parts(&part, 1);
  if (sqe.opcode == IORING_OP_READ) {
    return bedrock::syscalls::preadv2(fd.get(), parts, offset, RWF_NOWAIT);
  }
  return bedrock::syscalls::pwritev2(fd.get(), parts, offset, RWF_NOWAIT);
}

// What a Ring would answer to `sqe` now, or -EAGAIN if it has to wait, or
// -EOPNOTSUPP if the file cannot tell.
int Transfer(const io_uring_sqe &sqe) {
  absl::StatusOr<size_t> moved = TransferAt(sqe, static_cast<off_t>(sqe.off));
  // A ring ignores the offset for a file that has none.
  if (bedrock::CarriedErrno(moved.status()) == ESPIPE) {
    moved = TransferAt(sqe, -1);
  }
  return moved.ok() ? static_cast<int>(*moved)
                    : -bedrock::StatusToErrno(moved.status());
}

// The answer to a read whose bytes are all in memory, at an offset. Empty if
// they are not: less would look like the end of the file. A read at the file's
// own offset would move it.
std::optional<int> ReadFromMemory(const io_uring_sqe &sqe) {
  if (sqe.opcode != IORING_OP_READ || sqe.flags != 0 || sqe.ioprio != 0 ||
      sqe.rw_flags != 0 || sqe.fd < 0 || static_cast<off_t>(sqe.off) < 0) {
    return std::nullopt;
  }
  bedrock::BorrowedFd fd(sqe.fd);
  // With O_DIRECT the transfer waits for the disk whatever its flags say.
  absl::StatusOr<int> flags = bedrock::BlockOnPurpose(
      "the flags of an open file are in memory",
      [&] { return bedrock::syscalls::fcntl<F_GETFL>(fd.get()); });
  if (!flags.ok() || (*flags & O_DIRECT) != 0) return std::nullopt;
  int answer = Transfer(sqe);
  if (std::cmp_less(answer, sqe.len)) return std::nullopt;
  return answer;
}

// Whether the descriptor of `held` has its events now.
bool IsReady(const HeldOperation &held) {
  bedrock::BorrowedFd fd(held.entry.sqe.fd);
  absl::StatusOr<int16_t> ready =
      bedrock::syscalls::poll(fd.get(), held.events, 0);
  return ready.ok() && *ready != 0;
}

}  // namespace

ABSL_ATTRIBUTE_NOINLINE std::optional<int> PollRing::SubmitElsewhere(
    Operation &operation) {
  return blocking_.Submit(operation);
}

std::optional<int> PollRing::Submit(Operation &operation) {
  std::optional<RingEntry> entry = operation.Entry();
  if (!entry.has_value()) return SubmitElsewhere(operation);
  absl::StatusOr<std::optional<int16_t>> events = EventsOf(*entry);
  if (!events.ok() || !events->has_value()) {
    std::optional<int> read = ReadFromMemory(entry->sqe);
    // `blocking_` meets the same error, and gives it to the caller.
    if (!read.has_value()) return SubmitElsewhere(operation);
    held_.Add(
        {.operation = operation, .entry = *entry, .events = 0, .answer = read});
    return std::nullopt;
  }
  HeldOperation held = {
      .operation = operation, .entry = *entry, .events = **events};
  if (entry->sqe.opcode != IORING_OP_POLL_ADD) {
    // First, because poll(2) need not call a descriptor ready whose answer
    // needs no wait, such as that to a read of 0 bytes. RunOnce gives the
    // answer, so that a coroutine whose reads never wait leaves the others
    // their turns.
    int answer = Transfer(entry->sqe);
    if (answer != -EAGAIN && answer != -EOPNOTSUPP) held.answer = answer;
  }
  held_.Add(held);
  return std::nullopt;
}

void PollRing::Cancel(Operation &operation) {
  if (!held_.Cancel(operation)) blocking_.Cancel(operation);
}

bool PollRing::TryNow(HeldOperation &held, int16_t events) {
  if ((events & POLLNVAL) != 0) {
    held.answer = -EBADF;
    return true;
  }
  if (held.entry.sqe.opcode == IORING_OP_POLL_ADD) {
    held.answer = events;
    return true;
  }
  int answer = Transfer(held.entry.sqe);
  if (answer == -EAGAIN) {
    if (++held.in_vain < kMostInVain) return true;
    if (!IsReady(held)) {
      held.in_vain = 0;
      return true;
    }
  }
  if (answer != -EAGAIN && answer != -EOPNOTSUPP) {
    held.answer = answer;
    return true;
  }
  held.answer = SubmitElsewhere(held.operation);
  return held.answer.has_value();
}

absl::StatusOr<bool> PollRing::Wait() {
  // They close nothing, so they may go before the operations do.
  std::deque<bedrock::BorrowedFd> fds;
  std::vector<bedrock::syscalls::PollEntry> polled = {
      {.fd = wake_, .events = POLLIN}};
  for (const HeldOperation &held : held_.list()) {
    polled.push_back({.fd = fds.emplace_back(held.entry.sqe.fd).get(),
                      .events = held.events});
  }
  bool only_looks = held_.answered() > 0 || turns().any_put_off();
  RETURN_IF_ERROR(
      only_looks
          ? bedrock::syscalls::poll(polled, absl::ZeroDuration()).status()
          : bedrock::syscalls::poll(polled, absl::InfiniteDuration()).status());
  auto ready = polled.begin() + 1;
  HeldOperations::List &list = held_.list();
  for (auto held = list.begin(); held != list.end(); ++ready) {
    bool stays = held->answer.has_value() || ready->revents == 0 ||
                 TryNow(*held, ready->revents);
    held = stays ? std::next(held) : list.erase(held);
  }
  return polled.front().revents != 0;
}

absl::Status PollRing::RunOnce() {
  absl::StatusOr<bool> woken = Wait();
  // A signal.
  if (bedrock::CarriedErrno(woken.status()) == EINTR) return absl::OkStatus();
  RETURN_IF_ERROR(woken.status());
  if (*woken) {
    // Cleared before the call, so that a write during it wakes this again.
    RETURN_IF_ERROR(bedrock::syscalls::eventfd_read(wake_).status());
    on_wake_();
  }
  // One at a time, because a coroutine may start or cancel any. No more than
  // there are now, because one that it starts may have its answer already.
  for (size_t left = held_.answered(); left > 0; --left) {
    std::optional<AnsweredOperation> finished = held_.TakeAnswered();
    if (!finished.has_value()) break;
    finished->operation.Finish(finished->answer);
  }
  turns().RunPutOff();
  return absl::OkStatus();
}

}  // namespace co

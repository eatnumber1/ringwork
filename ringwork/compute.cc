// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/compute.h"

#include <cerrno>
#include <cstdint>
#include <optional>
#include <utility>

#include "absl/base/attributes.h"
#include "absl/functional/any_invocable.h"
#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/blocking.h"
#include "bedrock/compute_line.h"
#include "bedrock/compute_queue.h"
#include "ringwork/co.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"

namespace co {
namespace {

constexpr char kWhy[] =
    "locks that are held only to link a task, and to wake a thread";

// A task that ends in a function of its own, as a PoolWork does.
struct QueuedTask {
  QueuedTask(bedrock::Urgency how_soon, uint64_t memory,
             absl::AnyInvocable<void() &&> call)
      : task(how_soon, memory, std::move(call)) {}
  QueuedTask(const QueuedTask &) = delete;
  QueuedTask &operator=(const QueuedTask &) = delete;
  QueuedTask(QueuedTask &&) = delete;
  QueuedTask &operator=(QueuedTask &&) = delete;
  ~QueuedTask();

  bedrock::ComputeQueue::Task task;
};

ABSL_ATTRIBUTE_NOINLINE QueuedTask::~QueuedTask() = default;

// Carries one operation out, in a queue.
class TaskIo final : public Io {
 public:
  TaskIo(bedrock::ComputeQueue &queue, bedrock::Urgency how_soon,
         uint64_t memory, Inbox &inbox)
      : queue_(queue), how_soon_(how_soon), memory_(memory), inbox_(inbox) {}

  std::optional<int> Submit(Operation &operation) override {
    // Once it is answered the operation may go, and this with it.
    task_.emplace(how_soon_, memory_, [&operation, &inbox = inbox_] {
      inbox.Answer(operation, operation.Call());
    });
    bedrock::BlockOnPurpose(kWhy, [&] { queue_.Submit(task_->task); });
    return std::nullopt;
  }

  void Cancel(Operation &operation) override {
    bedrock::BlockOnPurpose(kWhy, [&] {
      if (queue_.Withdraw(task_->task)) inbox_.Answer(operation, -ECANCELED);
    });
  }

  Inbox &inbox() override { return inbox_; }

 private:
  bedrock::ComputeQueue &queue_;
  const bedrock::Urgency how_soon_;
  const uint64_t memory_;
  Inbox &inbox_;
  std::optional<QueuedTask> task_;
};

}  // namespace

Co<absl::Status> Compute(bedrock::ComputeQueue &queue,
                         bedrock::Urgency how_soon, uint64_t memory,
                         absl::FunctionRef<void()> call) {
  TaskIo io(queue, how_soon, memory, co_await internal::RequestInbox());
  absl::StatusOr<int> made = co_await Blocking(io, [&] {
    call();
    return 0;
  });
  co_return made.status();
}

}  // namespace co

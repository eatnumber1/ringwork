// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/io.h"

#include <coroutine>
#include <cstdint>
#include <optional>

#include "absl/base/attributes.h"
#include "bedrock/fd.h"
#include "bedrock/fd_raw.h"
#include "ringwork/turns.h"

namespace co {

Io::~Io() = default;

ABSL_ATTRIBUTE_NOINLINE PoolWork::~PoolWork() = default;

void RingEntry::SetFd(bedrock::DirFd fd) {
  sqe.fd = bedrock::FdAccess::Get(fd);
}

void RingEntry::SetNewDirectory(bedrock::DirFd fd) {
  // Where io_uring_prep_linkat and io_uring_prep_renameat put it.
  sqe.len = static_cast<uint32_t>(bedrock::FdAccess::Get(fd));
}

std::optional<RingEntry> Operation::Entry() const {
  if (!prepare_.has_value()) return std::nullopt;
  RingEntry entry = {};
  (*prepare_)(entry);
  return entry;
}

void Operation::AnswerEarly(int result) {
  if (!answered_early_) result_ = result;
  answered_early_ = true;
}

void Operation::Finish(int result) {
  if (!answered_early_) result_ = result;
  if (has_function_) {
    static_cast<FunctionOperation *>(this)->finished_(result_);
    return;
  }
  turns_->Run(waiter_);
}

Scope::Scope(Scope &parent, Reach reach)
    : io_(parent.io_),
      parent_(&parent),
      reach_(reach),
      cancelled_(reach == Reach::kWithParent && parent.cancelled_),
      next_(parent.children_) {
  if (next_ != nullptr) next_->previous_ = this;
  parent.children_ = this;
}

Scope::~Scope() {
  if (next_ != nullptr) next_->previous_ = previous_;
  if (previous_ != nullptr) {
    previous_->next_ = next_;
  } else if (parent_ != nullptr) {
    parent_->children_ = next_;
  }
}

void Scope::Cancel() {
  if (cancelled_) return;
  cancelled_ = true;
  for (Operation *operation = operations_; operation != nullptr;
       operation = operation->next_) {
    operation->io_->Cancel(*operation);
  }
  for (Scope *child = children_; child != nullptr; child = child->next_) {
    if (child->reach_ == Reach::kWithParent) child->Cancel();
  }
}

bool Scope::Submit(Operation &operation, std::coroutine_handle<> waiter) {
  operation.waiter_ = waiter;
  operation.turns_ = &io_.turns();
  if (operation.io_ == nullptr) operation.io_ = &io_;
  operation.next_ = operations_;
  if (operations_ != nullptr) operations_->previous_ = &operation;
  operations_ = &operation;
  std::optional<int> answer = operation.io_->Submit(operation);
  if (!answer.has_value()) return true;
  Remove(operation);
  operation.result_ = *answer;
  return false;
}

void Scope::Remove(Operation &operation) {
  if (operation.next_ != nullptr) {
    operation.next_->previous_ = operation.previous_;
  }
  if (operation.previous_ != nullptr) {
    operation.previous_->next_ = operation.next_;
  } else {
    operations_ = operation.next_;
  }
}

}  // namespace co

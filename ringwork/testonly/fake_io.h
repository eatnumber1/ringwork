// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_TESTONLY_FAKE_IO_H_
#define RINGWORK_TESTONLY_FAKE_IO_H_

#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/functional/any_invocable.h"
#include "ringwork/inbox.h"
#include "ringwork/io.h"

namespace co {

// An Io that finishes an operation when the test says so, in the order and with
// the result that the test says.
class FakeIo final : public Io {
 public:
  FakeIo() : FakeIo([] {}) {}
  // `wake` is the inbox's.
  explicit FakeIo(absl::AnyInvocable<void()> wake) : inbox_(std::move(wake)) {}

  std::optional<int> Submit(Operation &operation) override;
  // Dies if it is not in flight, which nobody may do.
  void Cancel(Operation &operation) override;
  Inbox &inbox() override { return inbox_; }

  // From here on an operation is called and finished as it is submitted.
  void FinishAtOnce() { at_once_ = true; }

  // How many operations wait for the test, the oldest first.
  size_t in_flight() const { return in_flight_.size(); }
  // Whether somebody asked for an early end of the operation at `index`.
  bool cancelled(size_t index) const { return in_flight_.at(index).cancelled; }

  // Finishes the operation at `index`: with what its call answers, or with
  // `result` and no call.
  void Finish(size_t index);
  void FinishWith(size_t index, int result);

 private:
  struct Entry {
    Operation *absl_nonnull operation;
    bool cancelled = false;
  };
  Operation &Take(size_t index);

  Inbox inbox_;
  std::vector<Entry> in_flight_;
  bool at_once_ = false;
};

}  // namespace co

#endif  // RINGWORK_TESTONLY_FAKE_IO_H_

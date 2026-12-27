// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_TESTONLY_FAKE_IO_H_
#define RINGWORK_TESTONLY_FAKE_IO_H_

#include <cstddef>
#include <optional>
#include <vector>

#include "absl/base/nullability.h"
#include "ringwork/io.h"

namespace ringwork {

// An Io that finishes an operation when the test says so, in the order and with
// the result that the test says.
class FakeIo final : public Io {
 public:
  std::optional<int> Submit(Operation &operation) override;
  void Cancel(Operation &operation) override;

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

  std::vector<Entry> in_flight_;
  bool at_once_ = false;
};

}  // namespace ringwork

#endif  // RINGWORK_TESTONLY_FAKE_IO_H_

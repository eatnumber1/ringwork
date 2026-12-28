// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// The operations that a PollRing has in flight itself, in the order in which
// they were started. ringwork/proof/held_operations_test.cc proves it.
#ifndef RINGWORK_HELD_OPERATIONS_H_
#define RINGWORK_HELD_OPERATIONS_H_

#include <cstddef>
#include <cstdint>
#include <list>
#include <optional>

#include "ringwork/io.h"

namespace co {

struct HeldOperation {
  Operation &operation;
  RingEntry entry;
  // What poll(2) is to wait for.
  int16_t events;
  // What Finish is to be given. Empty while it waits for its descriptor.
  std::optional<int> answer = std::nullopt;
  // How often it was ready and could do nothing.
  int in_vain = 0;
};

struct AnsweredOperation {
  Operation &operation;
  int answer;
};

class HeldOperations {
 public:
  using List = std::list<HeldOperation>;

  void Add(const HeldOperation &held);
  // Answers `operation` with -ECANCELED unless it has an answer. False when it
  // is not here.
  bool Cancel(const Operation &operation);
  // How many have an answer.
  size_t answered() const;
  // Takes the first out that has an answer.
  std::optional<AnsweredOperation> TakeAnswered();

  // For the PollRing, which answers those that are ready, and takes out those
  // that it gives away.
  List &list() { return list_; }

 private:
  List list_;
};

}  // namespace co

#endif  // RINGWORK_HELD_OPERATIONS_H_

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// What a PollRing has in flight, for every state of up to three operations.
#include "ringwork/held_operations.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "bedrock/proof/proved_test.h"
#include "gtest/gtest.h"
#include "ringwork/io.h"

namespace co {
namespace {

constexpr uint32_t kOperations = 3;

int NeverCalled() { return 0; }

// Holds the operations of the bits of `which`, those of `which_answered` with
// an answer of their own that is made of `answer`, and cancels the one
// `chosen`.
void CancelOne(uint32_t which, uint32_t which_answered, uint32_t chosen,
               uint32_t answer) {
  std::array<Operation, kOperations> operations = {
      Operation(NeverCalled), Operation(NeverCalled), Operation(NeverCalled)};
  std::array<bool, kOperations> is_held = {};
  std::array<std::optional<int>, kOperations> answers = {};
  HeldOperations held;
  for (uint32_t i = 0; i < kOperations; ++i) {
    is_held.at(i) = (which >> i & 1) != 0;
    if (!is_held.at(i)) continue;
    if ((which_answered >> i & 1) != 0) {
      answers.at(i) = static_cast<int>(answer + i);
    }
    held.Add({.operation = operations.at(i),
              .entry = {},
              .events = 0,
              .answer = answers.at(i)});
  }
  EXPECT_EQ(held.Cancel(operations.at(chosen)), is_held.at(chosen));
  if (is_held.at(chosen) && !answers.at(chosen).has_value()) {
    answers.at(chosen) = -ECANCELED;
  }
  size_t answered = 0;
  for (const std::optional<int> &one : answers) {
    answered += one.has_value() ? 1 : 0;
  }
  EXPECT_EQ(held.answered(), answered);
  SOMETIMES(answered == 0);
  SOMETIMES(answered == kOperations);
  for (size_t next = 0; next < kOperations; ++next) {
    std::optional<int> expected = answers.at(next);
    if (!expected.has_value()) continue;
    std::optional<AnsweredOperation> finished = held.TakeAnswered();
    EXPECT_TRUE(finished.has_value());
    if (!finished.has_value()) return;
    EXPECT_TRUE(&finished->operation == &operations.at(next));
    EXPECT_EQ(finished->answer, *expected);
  }
  EXPECT_FALSE(held.TakeAnswered().has_value());
}

// Any of three operations are held, any of those have any answer, and then any
// one is cancelled. Those with an answer come out once each, in the order in
// which they were started, with the first answer that they got.
//
// The loops go through every state, because crux cannot tell the operations of
// a list apart once it depends on an unknown which of them are there.
//
// Not covered: more than three operations, and what PollRing does with them,
// which depends on the kernel and is in poll_ring_test.
PROVED_TEST(HeldOperationsTest, EachIsTakenOnceWithItsAnswer) {
  uint32_t answer = bedrock::Any32("answer");
  constexpr uint32_t kStates = 1U << kOperations;
  for (uint32_t which = 0; which < kStates; ++which) {
    for (uint32_t which_answered = 0; which_answered < kStates;
         ++which_answered) {
      for (uint32_t chosen = 0; chosen < kOperations; ++chosen) {
        CancelOne(which, which_answered, chosen, answer);
      }
    }
  }
}

}  // namespace
}  // namespace co

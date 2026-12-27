// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_TESTONLY_CHOICES_H_
#define RINGWORK_TESTONLY_CHOICES_H_

#include <cstddef>
#include <vector>

namespace ringwork {

// Runs a test once for every way that its choices can go:
//
//   Choices choices;
//   do {
//     ... choices.Pick(2) ...
//   } while (choices.Next());
//
// What the test does has to follow from its choices alone.
class Choices {
 public:
  // One of 0 to `count` - 1. `count` is at least 1.
  size_t Pick(size_t count);

  // Goes on to the next way. False when there is none left.
  bool Next();

 private:
  struct Choice {
    size_t picked;
    size_t count;
  };
  std::vector<Choice> choices_;
  size_t made_ = 0;
};

}  // namespace ringwork

#endif  // RINGWORK_TESTONLY_CHOICES_H_

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/testonly/choices.h"

#include <cstddef>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace ringwork {
namespace {

using ::testing::ElementsAre;

TEST(ChoicesTest, GoesEveryWayOnce) {
  std::vector<std::vector<size_t>> ways;
  Choices choices;
  do {
    std::vector<size_t> way = {choices.Pick(2)};
    // A later choice may depend on an earlier one.
    if (way.front() == 1) way.push_back(choices.Pick(3));
    ways.push_back(way);
  } while (choices.Next());
  EXPECT_THAT(ways, ElementsAre(ElementsAre(0), ElementsAre(1, 0),
                                ElementsAre(1, 1), ElementsAre(1, 2)));
}

}  // namespace
}  // namespace ringwork

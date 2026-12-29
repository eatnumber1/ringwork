// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// How often coroutines ask malloc for memory, in a program of its own, which
// counts that.
#include "ringwork/frame_memory.h"

#include <cstddef>
#include <cstdlib>
#include <optional>
#include <utility>

#include "absl/base/nullability.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/testonly/fake_io.h"

namespace {
// What operator new gave and operator delete took back.
int given = 0;
int returned = 0;
// How large the last that it gave is.
size_t last_size = 0;
}  // namespace

void *absl_nonnull operator new(size_t size) {
  ++given;
  last_size = size;
  void *memory = std::malloc(size);
  if (memory == nullptr) std::abort();
  return memory;
}
void operator delete(void *absl_nullable memory) noexcept {
  if (memory != nullptr) ++returned;
  std::free(memory);
}
void operator delete(void *absl_nullable memory, size_t /*size*/) noexcept {
  ::operator delete(memory);
}

namespace co {
namespace {

using ::testing::Eq;
using ::testing::Gt;
using ::testing::Optional;

Co<int> Leaf(int answer) { co_return answer; }
Co<int> Sum(int first, int second) {
  int left = co_await Leaf(first);
  co_return left + co_await Leaf(second);
}

// How often a request asks operator new.
int GivenTo(FakeIo &io) {
  int before = given;
  Request<int> request(io, Sum(1, 2));
  request.Start();
  int during = given - before;
  EXPECT_THAT(request.result(), Optional(3));
  return during;
}

// No proof tried: operator new is the program's here, and crux's in a proof.
TEST(FrameMemoryTest, TheNextRequestTakesTheMemoryOfTheLast) {
  FrameMemory memory;
  FakeIo io;
  EXPECT_THAT(GivenTo(io), Gt(0));
  EXPECT_THAT(GivenTo(io), Eq(0));
}

// No proof tried: as above.
TEST(FrameMemoryTest, GivesTheMemoryBackAtItsEnd) {
  int left = given - returned;
  {
    FrameMemory memory;
    FakeIo io;
    EXPECT_THAT(GivenTo(io), Gt(0));
  }
  EXPECT_THAT(given - returned, Eq(left));
}

// No proof tried: as above.
TEST(FrameMemoryTest, ACoroutineMayOutliveIt) {
  FakeIo io;
  int left = given - returned;
  {
    std::optional<FrameMemory> memory(std::in_place);
    Request<int> request(io, Sum(1, 2));
    memory.reset();
    request.Start();
    EXPECT_THAT(request.result(), Optional(3));
  }
  EXPECT_THAT(given - returned, Eq(left));
}

// What the compiler does for a coroutine whose frame has `size` bytes.
void *absl_nonnull Begin(size_t size) {
  return internal::PromiseBase::operator new(size);
}
void End(void *absl_nonnull frame, size_t size) {
  internal::PromiseBase::operator delete(frame, size);
}

// No proof: tried with any three sizes, and crux did not end in five minutes,
// nor in two with sizes of at most 128 bytes. So this has each size that is
// kept, and one that is not.
TEST(FrameMemoryTest, IsLargeEnoughAndOfOneCoroutine) {
  // As in frame_memory.h.
  constexpr size_t kStep = 64;
  constexpr size_t kMost = 4096;
  for (size_t size = 1; size <= kMost + 1; ++size) {
    void *older = Begin(size);
    size_t room = last_size;
    FrameMemory memory;
    End(older, size);
    // The largest that can get the memory of `older`.
    size_t largest = size <= kMost ? (size + kStep - 1) / kStep * kStep : size;
    void *first = Begin(largest);
    void *second = Begin(largest);
    size_t second_room = last_size;
    EXPECT_NE(first, second) << size;
    if (first == older) {
      EXPECT_GE(room, largest) << size;
    }
    EXPECT_GE(second_room, largest) << size;
    End(first, largest);
    End(second, largest);
  }
}

}  // namespace
}  // namespace co

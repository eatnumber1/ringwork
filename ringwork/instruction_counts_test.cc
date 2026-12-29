// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// How many instructions ringwork takes for what coroutines do all the time. The
// kernel's are not in it. No proof tried: it is callgrind that counts.
#include "bedrock/testonly/instruction_counts.h"

#include <fcntl.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/fd.h"
#include "bedrock/syscalls.h"
#include "bedrock/testonly/assert_ok_and_assign.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/event.h"
#include "ringwork/io.h"
#include "ringwork/loop_io.h"
#include "ringwork/poll_ring.h"
#include "ringwork/ring.h"
#include "ringwork/syscalls.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

constexpr uint64_t kTimes = 100;
// chosen: as many as fit into one turn (Turns).
constexpr int kSteps = 50;

// All that is counted runs in here.
template <typename Work>
ABSL_ATTRIBUTE_NOINLINE void Counted(const Work &work) {
  for (uint64_t i = 0; i < kTimes; ++i) work();
}

template <typename Work>
void Count(std::string_view operation, const Work &work) {
  bedrock::CountInstructions(operation, [&] { Counted(work); });
}

Co<int> One() { co_return 1; }
Co<int> AwaitTasks() {
  int sum = 0;
  for (int i = 0; i < kSteps; ++i) sum += co_await One();
  co_return sum;
}

Generator<int> Ones() {
  for (int i = 0; i < kSteps; ++i) co_yield 1;
  co_return absl::OkStatus();
}
Co<int> AwaitValues() {
  int sum = 0;
  Generator<int> ones = Ones();
  while (const int *one = co_await ones.Next()) sum += *one;
  co_return sum;
}

Co<int> Call() {
  absl::StatusOr<int> one = co_await Blocking([] { return 1; });
  CHECK_OK(one);
  co_return *one;
}
Co<int> CallTwice() {
  auto [first, second] = co_await WhenAll(Call(), Call());
  co_return first + second;
}

Co<int> WaitFor(Event &event) {
  CHECK_OK(co_await event.Wait());
  co_return 1;
}

struct Waiting {
  Waiting(Io &io, Event &event) : request(io, WaitFor(event)) {}
  Request<int> request;
};

// What each of the requests holds that wait for one event.
void CountWaiting(std::string_view operation) {
  FakeIo io;
  Event event;
  std::vector<std::unique_ptr<Waiting>> all;
  all.reserve(kTimes);
  auto wait = [&] {
    all.push_back(std::make_unique<Waiting>(io, event));
    all.back()->request.Start();
  };
  bedrock::CountHeld(operation, [&] { Counted(wait); });
  event.Set();
  io.inbox().FinishAnswered();
  for (const auto &one : all) CHECK_EQ(one->request.result(), 1);
}

// Coroutines that wait for nothing, or for what the test finishes.
void CountCoroutine(std::string_view operation) {
  FakeIo io;
  if (operation == "task50" || operation == "value50") {
    Count(operation, [&] {
      Request<int> request(
          io, operation == "task50" ? AwaitTasks() : AwaitValues());
      request.Start();
      CHECK_EQ(request.result(), kSteps);
    });
  } else if (operation == "event") {
    Count(operation, [&] {
      Event event;
      Request<int> request(io, WaitFor(event));
      request.Start();
      event.Set();
      io.inbox().FinishAnswered();
      CHECK_EQ(request.result(), 1);
    });
  } else {
    int calls = operation == "group" ? 2 : 1;
    Count(operation, [&] {
      Request<int> request(io, calls == 2 ? CallTwice() : Call());
      request.Start();
      for (int i = 0; i < calls; ++i) io.Finish(0);
      CHECK_EQ(request.result(), calls);
    });
  }
}

// A byte read through a loop of the thread's own.
void CountRead(std::string_view operation) {
  FakeIo blocking;
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor wake,
                       bedrock::syscalls::eventfd(0));
  ASSERT_OK_AND_ASSIGN(bedrock::FileDescriptor zero,
                       bedrock::syscalls::open("/dev/zero", O_RDONLY));
  std::unique_ptr<LoopIo> loop;
  if (operation == "poll_ring_read") {
    loop = std::make_unique<PollRing>(blocking, wake, [] {});
  } else {
    // chosen: more than there ever are at once.
    constexpr unsigned kEntries = 8;
    ASSERT_OK_AND_ASSIGN(loop, Ring::Create(kEntries, blocking, wake, [] {}));
  }
  auto read = [&] {
    char byte = 'x';
    Request<absl::StatusOr<size_t>> request(
        *loop, syscalls::read(zero, &byte, sizeof(byte)));
    request.Start();
    while (!request.result().has_value()) CHECK_OK(loop->RunOnce());
    CHECK_OK(*request.result());
  };
  // The first time a Ring also asks for `wake`.
  read();
  Count(operation, read);
}

TEST(InstructionCountsTest, EachOperationHasItsNumber) {
  constexpr std::array<std::string_view, 8> kOperations = {
      "task50", "value50",   "call",          "group",
      "event",  "ring_read", "poll_ring_read", "waiting"};
  constexpr std::array<std::string_view, 1> kHeld = {"waiting"};
  constexpr std::array<std::string_view, 1> kTestOnly = {"co::FakeIo::"};
  bedrock::ExpectPinnedInstructions(
      {.names = kOperations,
       .code = {.loop_entry = "void co::(anonymous namespace)::Counted<",
                .test_only = kTestOnly,
                .trampolines = kTestOnly,
                .hooks = {}},
       .held = kHeld},
      [](std::string_view operation) {
        if (operation.ends_with("ring_read")) {
          CountRead(operation);
        } else if (operation == "waiting") {
          CountWaiting(operation);
        } else {
          CountCoroutine(operation);
        }
      });
}

}  // namespace
}  // namespace co

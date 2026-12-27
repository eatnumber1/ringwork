// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "ringwork/status_macros.h"

#include <cerrno>
#include <memory>
#include <utility>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "bedrock/status.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ringwork/co.h"
#include "ringwork/testonly/fake_io.h"

namespace co {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Optional;
using ::testing::Pointee;

using Number = absl::StatusOr<int>;

// What the Io answers.
Co<Number> Step() {
  co_return co_await Blocking([] { return 0; });
}
Co<absl::Status> StatusOfStep() { co_return (co_await Step()).status(); }

Co<absl::Status> TwoSteps() {
  CO_RETURN_IF_ERROR(co_await StatusOfStep());
  CO_RETURN_IF_ERROR(co_await StatusOfStep()) << "at the second";
  co_return absl::OkStatus();
}

TEST(CoReturnIfErrorTest, GoesOnUntilTheFirstError) {
  FakeIo io;
  Request<absl::Status> request(io, TwoSteps());
  request.Start();
  io.FinishWith(0, 0);
  EXPECT_FALSE(request.result().has_value());
  io.FinishWith(0, -ENOENT);
  EXPECT_THAT(request.result(), Optional(StatusIs(absl::StatusCode::kNotFound,
                                                  HasSubstr("at the second"))));
}

TEST(CoReturnIfErrorTest, EndsAtTheFirstError) {
  FakeIo io;
  Request<absl::Status> request(io, TwoSteps());
  request.Start();
  io.FinishWith(0, -EIO);
  EXPECT_THAT(io.in_flight(), Eq(0u));
  EXPECT_THAT(
      bedrock::StatusToErrno(request.result().value_or(absl::OkStatus())),
      Eq(EIO));
}

TEST(CoReturnIfErrorTest, GoesOnWithoutAnError) {
  FakeIo io;
  io.FinishAtOnce();
  Request<absl::Status> request(io, TwoSteps());
  request.Start();
  EXPECT_THAT(request.result().value_or(absl::InternalError("")), IsOk());
}

Co<absl::StatusOr<std::unique_ptr<int>>> Box() {
  CO_ASSIGN_OR_RETURN(int number, co_await Step());
  co_return std::make_unique<int>(number);
}
// Its value cannot be copied, and its type is another than the Status's.
Co<absl::StatusOr<std::unique_ptr<int>>> Reboxed() {
  CO_ASSIGN_OR_RETURN(std::unique_ptr<int> box, co_await Box(),
                      _ << "in the box");
  *box += 1;
  co_return std::move(box);
}

TEST(CoAssignOrReturnTest, GivesTheValue) {
  FakeIo io;
  Request<absl::StatusOr<std::unique_ptr<int>>> request(io, Reboxed());
  request.Start();
  io.FinishWith(0, 1);
  EXPECT_THAT(request.result(), Optional(IsOkAndHolds(Pointee(2))));
}

TEST(CoAssignOrReturnTest, EndsAtAnError) {
  FakeIo io;
  Request<absl::StatusOr<std::unique_ptr<int>>> request(io, Reboxed());
  request.Start();
  io.FinishWith(0, -ENOENT);
  EXPECT_THAT(request.result(), Optional(StatusIs(absl::StatusCode::kNotFound,
                                                  HasSubstr("in the box"))));
}

Generator<int> Numbers() {
  while (true) {
    CO_ASSIGN_OR_RETURN(int number, co_await Step());
    co_yield number;
  }
}
Co<absl::Status> EndOfNumbers(int &sum) {
  Generator<int> numbers = Numbers();
  while (const int *absl_nullable number = co_await numbers.Next()) {
    sum += *number;
  }
  co_return numbers.status();
}

TEST(CoAssignOrReturnTest, EndsAGenerator) {
  FakeIo io;
  int sum = 0;
  Request<absl::Status> request(io, EndOfNumbers(sum));
  request.Start();
  io.FinishWith(0, 2);
  io.FinishWith(0, 1);
  io.FinishWith(0, -EIO);
  EXPECT_THAT(sum, Eq(2 + 1));
  EXPECT_THAT(
      bedrock::StatusToErrno(request.result().value_or(absl::OkStatus())),
      Eq(EIO));
}

}  // namespace
}  // namespace co

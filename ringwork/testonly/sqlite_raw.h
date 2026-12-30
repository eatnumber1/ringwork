// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef RINGWORK_TESTONLY_SQLITE_RAW_H_
#define RINGWORK_TESTONLY_SQLITE_RAW_H_

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"
#include "bedrock/sqlite.h"
#include "ringwork/co.h"
#include "ringwork/sqlite.h"

namespace co {

// A Use of one SqliteCalls::Raw.
Co<absl::Status> UseRaw(
    SqliteConnection &database,
    absl::FunctionRef<absl::Status(bedrock::sqlite3::Connection &)> call);

}  // namespace co

#endif  // RINGWORK_TESTONLY_SQLITE_RAW_H_

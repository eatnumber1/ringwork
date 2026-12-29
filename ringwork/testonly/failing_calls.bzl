# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""What a test that links //ringwork/testonly:failing_calls has in linkopts."""

FAILING_CALLS = ["-Wl,--wrap=" + call for call in [
    "open64",
    "stat64",
    "fstat64",
    "faccessat",
    "fallocate64",
    "getcwd",
    "read",
    "preadv64v2",
    "pwrite64",
    "ftruncate64",
    "fchmod",
    "fcntl64",
    "mmap64",
    "unlink",
]]

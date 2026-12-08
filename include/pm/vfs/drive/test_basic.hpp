#pragma once

#include <string>

namespace pm::vfs::drive {

struct BasicTestReport {
    bool ok = false;
    int passed = 0;
    int failed = 0;
    std::string json; // full report for the CLI / orchestrator
};

/// In-process P0 facade tests (no WinFsp, no network).
[[nodiscard]] BasicTestReport run_basic_tests();

} // namespace pm::vfs::drive

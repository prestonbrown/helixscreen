// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_crash_heap_snapshot.cpp
 * @brief The crash record's heap lines survive a crash in the middle of a refresh.
 *
 * The main loop refreshes the cached heap snapshot while the process runs, and
 * a fatal signal can land anywhere inside that refresh. The record must then
 * carry the last complete snapshot: not a half-written one, and not none.
 */

#include "system/crash_handler.h"

#include <chrono>
#include <csignal>
#include <filesystem>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

#if defined(__linux__)

namespace {

namespace fs = std::filesystem;

/// A resident size no real process has while running this test's child.
constexpr long kHalfWrittenRssKb = 0x5a5a5a;

class HeapSnapshotFixture {
  public:
    HeapSnapshotFixture() {
        temp_dir_ = fs::temp_directory_path() /
                    ("helix_crash_heap_" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(temp_dir_);
        crash_path_ = (temp_dir_ / "crash.txt").string();
    }
    ~HeapSnapshotFixture() {
        std::error_code ec;
        fs::remove_all(temp_dir_, ec);
    }

    [[nodiscard]] std::string crash_path() const {
        return crash_path_;
    }

  private:
    fs::path temp_dir_;
    std::string crash_path_;
};

} // namespace

TEST_CASE_METHOD(
    HeapSnapshotFixture,
    "Crash: a crash in the middle of a refresh records the last complete heap snapshot",
    "[telemetry][crash][heap_snapshot][subprocess]") {
    pid_t pid = fork();

    if (pid == 0) {
        crash_handler::install(crash_path());
        crash_handler::refresh_heap_snapshot();
        // The next refresh, stopped after one field of its storage.
        crash_handler::detail::open_heap_snapshot_update().rss_kb = kHalfWrittenRssKb;
        raise(SIGABRT);
        _exit(99);
    }
    REQUIRE(pid > 0);

    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 128 + SIGABRT);

    auto result = crash_handler::read_crash_file(crash_path());
    REQUIRE(result.contains("heap_rss_kb"));
    const long rss_kb = result["heap_rss_kb"];
    CHECK(rss_kb != kHalfWrittenRssKb);
    CHECK(rss_kb > 0);
}

#endif // __linux__

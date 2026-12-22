// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;

/// A scratch directory holding one crash file.
class CrashTestFixture {
  public:
    CrashTestFixture() {
        temp_dir_ = fs::temp_directory_path() /
                    ("helix_crash_test_" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(temp_dir_);
        crash_path_ = (temp_dir_ / "crash.txt").string();
    }

    ~CrashTestFixture() {
        std::error_code ec;
        fs::remove_all(temp_dir_, ec);
    }

    [[nodiscard]] std::string crash_path() const {
        return crash_path_;
    }
    [[nodiscard]] fs::path temp_dir() const {
        return temp_dir_;
    }

    /// Write a mock crash file with the given content
    void write_crash_file(const std::string& content) const {
        std::ofstream ofs(crash_path_);
        ofs << content;
        ofs.close();
    }

    /// Write a realistic crash file matching the signal handler's output format
    void write_realistic_crash_file() const {
        write_crash_file("signal:11\n"
                         "name:SIGSEGV\n"
                         "version:0.9.6\n"
                         "timestamp:1707350400\n"
                         "uptime:3600\n"
                         "bt:0x0040abcd\n"
                         "bt:0x0040ef01\n"
                         "bt:0x00401234\n");
    }

  private:
    fs::path temp_dir_;
    std::string crash_path_;
};

/// Runs @p body in a forked child and returns the child's wait status. A body
/// that returns exits 99.
template <class Body> inline int run_child(Body body) {
    pid_t pid = fork();
    if (pid == 0) {
        body();
        _exit(99);
    }
    REQUIRE(pid > 0);
    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    return status;
}

/// The handler ends the process with 128 + signal, which the watchdog respawns on.
inline void require_crash_exit(int status, int sig) {
    INFO("raw status = " << status);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 128 + sig);
}

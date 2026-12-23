// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/helix_paths.h"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;
using namespace helix::paths;

namespace {

// RAII save/restore of an environment variable so tests don't leak state.
class EnvVarGuard {
  public:
    explicit EnvVarGuard(const char* name) : name_(name) {
        const char* v = std::getenv(name);
        had_ = v != nullptr;
        if (had_) {
            saved_ = v;
        }
    }
    ~EnvVarGuard() {
        if (had_) {
            ::setenv(name_.c_str(), saved_.c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }
    void set(const std::string& value) {
        ::setenv(name_.c_str(), value.c_str(), 1);
    }
    void unset() {
        ::unsetenv(name_.c_str());
    }

  private:
    std::string name_;
    bool had_ = false;
    std::string saved_;
};

// A unique, empty, writable temp directory.
fs::path make_tmp_dir(const std::string& tag) {
    fs::path base =
        fs::temp_directory_path() / ("helix_paths_" + tag + "_" + std::to_string(::getpid()));
    fs::remove_all(base);
    fs::create_directories(base);
    return base;
}

} // namespace

TEST_CASE("dirname edge cases", "[helix_paths]") {
    CHECK(dirname("/a/b/c.tar.gz") == "/a/b");
    CHECK(dirname("/a/b/") == "/a");
    CHECK(dirname("file") == ".");
    CHECK(dirname("/file") == "/");
    CHECK(dirname("/") == "/");
    CHECK(dirname("") == ".");
}

TEST_CASE("xdg_data_home chain", "[helix_paths]") {
    EnvVarGuard xdg_guard("XDG_DATA_HOME");
    EnvVarGuard home_guard("HOME");

    // XDG set wins.
    xdg_guard.set("/xdg/data");
    home_guard.set("/home/tester");
    CHECK(xdg_data_home() == "/xdg/data");

    // XDG unset -> HOME/.local/share.
    xdg_guard.unset();
    CHECK(xdg_data_home() == "/home/tester/.local/share");

    // Neither -> "" (no /tmp hard-fallback here).
    home_guard.unset();
    CHECK(xdg_data_home() == "");
}

TEST_CASE("probe_writable accepts a writable dir without residue and nothing else",
          "[helix_paths]") {
    const fs::path dir = make_tmp_dir("probe");
    CHECK(probe_writable(dir.string(), 0));
    CHECK(fs::is_empty(dir));
    CHECK_FALSE(probe_writable("/no/such/path/really/unlikely/xyz", 0));
    CHECK_FALSE(probe_writable(dir.string(), UINT64_MAX)); // short on space

    // An existing but unwritable dir, which the cache sites depend on being refused. Root
    // ignores permission bits.
    if (::geteuid() != 0) {
        const fs::path locked = dir / "locked";
        fs::create_directories(locked);
        fs::permissions(locked, fs::perms::none);
        CHECK_FALSE(probe_writable(locked.string(), 0));
        fs::permissions(locked, fs::perms::owner_all); // restore so cleanup works
    }
    fs::remove_all(dir);
}

// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/helix_paths.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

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

TEST_CASE("strip_trailing_slash edge cases", "[helix_paths]") {
    CHECK(strip_trailing_slash("/a/b/") == "/a/b");
    CHECK(strip_trailing_slash("/") == "/");
    CHECK(strip_trailing_slash("/a///") == "/a");
    CHECK(strip_trailing_slash("") == "");
    CHECK(strip_trailing_slash("/a/b") == "/a/b"); // no trailing slash: unchanged
}

TEST_CASE("expand_home resolves a leading ~ as Moonraker's expanduser() does", "[helix_paths]") {
    CHECK(expand_home("~/printer_data/comms/klippy.sock", "/home/pi") ==
          "/home/pi/printer_data/comms/klippy.sock");
    CHECK(expand_home("~", "/home/pi") == "/home/pi");
    CHECK(expand_home("/tmp/klippy.sock", "/home/pi") == "/tmp/klippy.sock");
    CHECK(expand_home("~other/klippy.sock", "/home/pi") == "~other/klippy.sock");
    // configparser runs no interpolation and expanduser() reads only ~.
    CHECK(expand_home("$HOME/helixscreen", "/home/pi") == "$HOME/helixscreen");
    CHECK(expand_home("~/klippy.sock", "") == "~/klippy.sock");
}

TEST_CASE("home honors an absolute, clean HOME only", "[helix_paths]") {
    EnvVarGuard home_guard("HOME");
    const struct {
        const char* value; // null: unset
        const char* home;
    } rows[] = {
        {"/home/tester", "/home/tester"},
        {"", ""},
        {"relative/path", ""},
        {nullptr, ""},
        // A control character: rejected, not passed through.
        {"/home/\x01"
         "bad",
         ""},
    };
    for (const auto& row : rows) {
        INFO((row.value ? row.value : "(unset)"));
        row.value ? home_guard.set(row.value) : home_guard.unset();
        CHECK(home() == row.home);
    }
}

TEST_CASE("xdg_cache_bases ordered candidates", "[helix_paths]") {
    EnvVarGuard xdg_guard("XDG_CACHE_HOME");
    EnvVarGuard home_guard("HOME");

    // XDG set + HOME set -> both candidates, XDG first (the fallback chain).
    xdg_guard.set("/xdg/cache");
    home_guard.set("/home/tester");
    CHECK(xdg_cache_bases() == std::vector<std::string>{"/xdg/cache", "/home/tester/.cache"});

    // XDG unset -> only HOME/.cache.
    xdg_guard.unset();
    CHECK(xdg_cache_bases() == std::vector<std::string>{"/home/tester/.cache"});

    // Neither -> empty.
    home_guard.unset();
    CHECK(xdg_cache_bases().empty());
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

TEST_CASE("is_writable_dir true/false", "[helix_paths]") {
    fs::path dir = make_tmp_dir("writable");
    CHECK(is_writable_dir(dir.string()));
    CHECK_FALSE(is_writable_dir("/no/such/path/really/unlikely/xyz"));
    CHECK_FALSE(is_writable_dir(""));

    // chmod-000 dir is unwritable, but root ignores permission bits.
    if (::geteuid() != 0) {
        fs::path locked = dir / "locked";
        fs::create_directories(locked);
        fs::permissions(locked, fs::perms::none);
        CHECK_FALSE(is_writable_dir(locked.string()));
        fs::permissions(locked, fs::perms::owner_all); // restore so remove_all works
    }
    fs::remove_all(dir);
}

TEST_CASE("ensure_dir creates nested, idempotent", "[helix_paths]") {
    fs::path base = make_tmp_dir("ensure");
    fs::path nested = base / "a" / "b" / "c";

    CHECK(ensure_dir(nested.string()));
    CHECK(fs::exists(nested));
    CHECK(fs::is_directory(nested));

    // Second call is idempotent.
    CHECK(ensure_dir(nested.string()));

    fs::remove_all(base);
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

TEST_CASE("first_writable_dir returns the first candidate that is writable and has room",
          "[helix_paths]") {
    const fs::path a = make_tmp_dir("fwd_a");
    const fs::path b = make_tmp_dir("fwd_b");
    const std::string missing = "/no/such/path/really/unlikely/xyz";

    CHECK(first_writable_dir({a.string(), b.string()}) == a.string());
    CHECK(first_writable_dir({missing, b.string()}) == b.string());
    CHECK(first_writable_dir({}) == "");
    CHECK(first_writable_dir({missing, missing + "2"}) == "");
    CHECK(first_writable_dir({a.string()}, UINT64_MAX) == "");

    if (::geteuid() != 0) {
        const fs::path locked = a / "locked";
        fs::create_directories(locked);
        fs::permissions(locked, fs::perms::owner_read | fs::perms::owner_exec);
        CHECK(first_writable_dir({locked.string(), b.string()}) == b.string());
        fs::permissions(locked, fs::perms::owner_all); // restore so cleanup works
    }
    fs::remove_all(a);
    fs::remove_all(b);
}

TEST_CASE("is_ram_backed separates tmpfs from storage", "[helix_paths]") {
    // A path we cannot stat answers "not RAM" — the predicate gates a warning,
    // and a warning invented from a failed syscall is noise.
    CHECK_FALSE(is_ram_backed(""));
    CHECK_FALSE(is_ram_backed("/no/such/path/really/unlikely/xyz"));

#if defined(__linux__)
    // /dev/shm is tmpfs on every Linux that has it; a build host without one
    // cannot exercise the positive case.
    if (fs::exists("/dev/shm")) {
        CHECK(is_ram_backed("/dev/shm"));
    }
    // The tree the tests are running from is real storage.
    CHECK_FALSE(is_ram_backed(fs::current_path().string()));

    // Resolves through symlinks: the CC1 reaches tmpfs as /tmp -> /var/tmp ->
    // /var/volatile/tmp, and a predicate that stopped at the link would miss it.
    fs::path link = fs::temp_directory_path() / "helix_ram_link_test";
    fs::remove(link);
    if (fs::exists("/dev/shm")) {
        std::error_code ec;
        fs::create_directory_symlink("/dev/shm", link, ec);
        if (!ec) {
            CHECK(is_ram_backed(link.string()));
            fs::remove(link);
        }
    }
#endif
}

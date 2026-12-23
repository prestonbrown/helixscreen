// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/file_io.h"
#include "helix_fs.h"
#include "system/helix_paths.h"
#include "test_helpers/unique_temp_dir.h"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace hfs = helix::fs;
namespace sfs = std::filesystem;

namespace {

struct ScratchDir {
    std::string path = helix::test::unique_temp_dir("helix_fs");
    ScratchDir() {
        sfs::create_directories(path);
    }
    ~ScratchDir() {
        std::error_code ec;
        sfs::remove_all(path, ec);
    }
    std::string at(const std::string& name) const {
        return path + "/" + name;
    }
};

void touch(const std::string& p, const std::string& body = "x") {
    REQUIRE(helix::text_io::write_file(p, body));
}

// Path shapes the tree actually builds: sysfs and /proc paths, asset and cache
// files, config backups, and the degenerate cases around separators and dots.
const std::vector<std::string> kPaths = {
    "",
    "/",
    "//",
    "///",
    "///a",
    "a",
    "/a",
    "//a",
    "a/",
    "/a/",
    "a/b",
    "a//b",
    "a/b/",
    "a/b//",
    "/sys/class/net/wlan0/operstate",
    "/proc/1234/cmdline",
    "assets/images/printers/voron.png",
    "cache/thumbs/abc123.bin",
    "config/printer.cfg.bak",
    "settings.json.pre-migration",
    ".bashrc",
    "dir/.hidden",
    "archive.tar.gz",
    "noext.",
    ".",
    "..",
    "a/.",
    "a/..",
    "./a",
    "../a",
    "a/./b",
    "a/b/../c",
    "a/b/../../c",
    "../../x",
    "/..",
    "/../a",
    "/a/b/..",
    "a/../..",
    "a/b/../",
    "./",
    "a//./b/",
};

// POSIX leaves a leading run of two or more slashes implementation-defined, and libc++ and
// libstdc++ disagree on these inputs, so they are not compared against std:: here.
bool has_leading_slash_run(std::string_view p) {
    return p.size() >= 2 && p[0] == '/' && p[1] == '/';
}
} // namespace

TEST_CASE("helix::fs path helpers agree with std::filesystem::path", "[helix_fs]") {
    for (const std::string& p : kPaths) {
        CAPTURE(p);
        const sfs::path sp(p);
        CHECK(hfs::filename(p) == sp.filename().string());
        CHECK(hfs::stem(p) == sp.stem().string());
        CHECK(hfs::extension(p) == sp.extension().string());
        if (has_leading_slash_run(p)) {
            continue; // implementation-defined
        }
        CHECK(hfs::parent_path(p) == sp.parent_path().string());
        CHECK(hfs::lexically_normal(p) == sp.lexically_normal().string());
    }
}

TEST_CASE("helix::fs symlinks: queries follow them, is_symlink and remove do not", "[helix_fs]") {
    ScratchDir d;
    touch(d.at("target"));
    REQUIRE(::symlink(d.at("target").c_str(), d.at("link").c_str()) == 0);
    REQUIRE(::symlink(d.at("nowhere").c_str(), d.at("dangling").c_str()) == 0);

    CHECK(hfs::is_symlink(d.at("link")));
    CHECK(hfs::is_regular_file(d.at("link")));
    CHECK(hfs::is_symlink(d.at("dangling")));
    CHECK_FALSE(hfs::exists(d.at("dangling")));
    CHECK_FALSE(hfs::is_symlink(d.at("target")));

    CHECK(hfs::remove(d.at("dangling")));
    CHECK(hfs::remove(d.at("link")));
    CHECK(hfs::exists(d.at("target")));
}

TEST_CASE("helix::fs remove_all removes a tree and never follows a symlink out of it",
          "[helix_fs]") {
    ScratchDir d;
    sfs::create_directories(d.at("outside"));
    touch(d.at("outside/keep"));
    sfs::create_directories(d.at("tree/a/b"));
    touch(d.at("tree/top"));
    touch(d.at("tree/a/b/deep"));
    REQUIRE(::symlink(d.at("outside").c_str(), d.at("tree/a/link").c_str()) == 0);

    CHECK(hfs::remove_all(d.at("tree")));
    CHECK_FALSE(sfs::exists(d.at("tree")));
    CHECK(sfs::exists(d.at("outside/keep")));

    CHECK(hfs::remove_all(d.at("tree"))); // already gone
    touch(d.at("file"));
    CHECK(hfs::remove_all(d.at("file")));
    CHECK_FALSE(sfs::exists(d.at("file")));
}

TEST_CASE("helix::fs canonical and space_available on a real directory", "[helix_fs]") {
    ScratchDir d;
    touch(d.at("f"));
    const auto c = hfs::canonical(d.path + "/./f");
    REQUIRE(c.has_value());
    CHECK(*c == sfs::canonical(d.at("f")).string());
    CHECK_FALSE(hfs::canonical(d.at("missing")).has_value());

    // Free space moves between two calls; bound it by the volume instead.
    const auto avail = hfs::space_available(d.path);
    REQUIRE(avail.has_value());
    CHECK(*avail > 0);
    CHECK(*avail <= sfs::space(d.path).capacity);

    CHECK(hfs::is_owner_executable("/bin/sh"));
    CHECK_FALSE(hfs::is_owner_executable(d.at("f")));
}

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

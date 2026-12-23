// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/file_io.h"
#include "helix_fs.h"

#include <cerrno>
#include <cstdlib>
#include <functional>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

// A thread barred from storage (the ESP32 HTTP lane, whose PSRAM stack cannot
// survive a flash access) gets a refusal from every entry point instead of
// reaching the filesystem; every other thread is unaffected.
TEST_CASE("helix_fs: a thread barred from storage is refused, others are not",
          "[helix_fs][storage_guard]") {
    char tmpl[] = "/tmp/helix_storage_guard_XXXXXX";
    REQUIRE(mkdtemp(tmpl) != nullptr);
    const std::string dir = tmpl;
    const std::string file = dir + "/f.txt";
    REQUIRE(helix::text_io::write_file(file, "hello"));
    const std::string new_dir = dir + "/made/here";

    const std::string exe = dir + "/run.sh";
    REQUIRE(helix::text_io::write_file(exe, "#!/bin/sh\n"));
    REQUIRE(::chmod(exe.c_str(), 0755) == 0);
    const std::string link = dir + "/link";
    REQUIRE(::symlink(file.c_str(), link.c_str()) == 0);
    const std::string renamed = dir + "/renamed.txt";
    const std::string copied = dir + "/copy.txt";
    const std::string written = dir + "/written.txt";

    // Every entry point, called on the barred thread. True means it reached the filesystem.
    namespace fs = helix::fs;
    namespace tio = helix::text_io;
    int exists_errno = 0;
    const std::pair<const char*, std::function<bool()>> calls[] = {
        {"exists",
         [&] {
             const bool found = fs::exists(file);
             exists_errno = errno;
             return found;
         }},
        {"is_directory", [&] { return fs::is_directory(dir); }},
        {"is_regular_file", [&] { return fs::is_regular_file(file); }},
        {"is_symlink", [&] { return fs::is_symlink(link); }},
        {"is_owner_executable", [&] { return fs::is_owner_executable(exe); }},
        {"mtime_ns", [&] { return fs::mtime_ns(file).has_value(); }},
        {"space_available", [&] { return fs::space_available(dir).has_value(); }},
        {"canonical", [&] { return fs::canonical(file).has_value(); }},
        // Relative, so a missing guard would create the first component even though every
        // later stat is refused.
        {"create_directories", [&] { return fs::create_directories("made/here"); }},
        {"remove", [&] { return fs::remove(file); }},
        {"rename", [&] { return fs::rename(file, renamed); }},
        {"copy_file", [&] { return fs::copy_file(file, copied); }},
        {"list_dir", [&] { return fs::list_dir(dir).has_value(); }},
        {"read_file", [&] { return tio::read_file(file).has_value(); }},
        {"file_size", [&] { return tio::file_size(file).has_value(); }},
        {"write_file", [&] { return tio::write_file(written, "x"); }},
        {"write_file_atomic", [&] { return tio::write_file_atomic(written, "x"); }},
    };
    std::vector<std::string> reached;
    char cwd[4096];
    REQUIRE(::getcwd(cwd, sizeof(cwd)) != nullptr);
    REQUIRE(::chdir(dir.c_str()) == 0);
    std::thread barred([&] {
        fs::forbid_storage_on_this_thread("test_lane");
        for (const auto& [name, call] : calls) {
            if (call()) {
                reached.emplace_back(name);
            }
        }
    });
    barred.join();
    REQUIRE(::chdir(cwd) == 0);

    CHECK(reached == std::vector<std::string>{});
    CHECK(exists_errno == EPERM);

    // Nothing reached the disk, and this thread still can.
    CHECK_FALSE(helix::fs::exists(new_dir));
    CHECK_FALSE(helix::fs::exists(dir + "/made"));
    CHECK_FALSE(helix::fs::exists(renamed));
    CHECK_FALSE(helix::fs::exists(copied));
    CHECK_FALSE(helix::fs::exists(written));
    CHECK(helix::fs::exists(file));
    CHECK(helix::fs::is_symlink(link));
    CHECK(helix::fs::space_available(dir).has_value());
    CHECK(helix::text_io::read_file(file) == std::optional<std::string>("hello"));

    for (const auto& p : {link, exe, file})
        REQUIRE(helix::fs::remove(p));
    REQUIRE(helix::fs::remove(dir));
}

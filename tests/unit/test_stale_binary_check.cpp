// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: the code under test is the test binary's own startup check
// (tests/test_helpers/stale_binary_check.h), which ships in no product.

#include "scope_exit.h"
#include "test_helpers/scoped_env.h"
#include "test_helpers/stale_binary_check.h"
#include "test_helpers/unique_temp_dir.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include "catch_amalgamated.hpp"

using helix::test::warn_if_binary_stale;

namespace {

constexpr const char* kBuilt = "a54377f64211b56c1e215f174a47a461ea8e80df clean";

/// A scratch directory holding a fake scripts/tree_stamp.sh with the given
/// body, made the working directory until the scope ends.
class FakeTreeStampDir {
  public:
    explicit FakeTreeStampDir(const std::string& body)
        : dir_(helix::test::unique_temp_dir("stale_binary_check")),
          old_cwd_(std::filesystem::current_path()) {
        std::filesystem::create_directories(dir_ + "/scripts");
        const std::string script = dir_ + "/scripts/tree_stamp.sh";
        std::ofstream(script) << "#!/bin/sh\n" << body << "\n";
        std::filesystem::permissions(script, std::filesystem::perms::owner_all);
        std::filesystem::current_path(dir_);
    }
    ~FakeTreeStampDir() {
        std::error_code ec;
        std::filesystem::current_path(old_cwd_, ec);
        std::filesystem::remove_all(dir_, ec);
    }
    FakeTreeStampDir(const FakeTreeStampDir&) = delete;
    FakeTreeStampDir& operator=(const FakeTreeStampDir&) = delete;

  private:
    std::string dir_;
    std::filesystem::path old_cwd_;
};

/// Everything warn_if_binary_stale() writes to stderr while `fn` runs.
template <typename Fn> std::string capture_stderr(Fn fn) {
    const std::string path = helix::test::unique_temp_file("stale_binary_stderr", "txt");
    fflush(stderr);
    const int saved = dup(fileno(stderr));
    REQUIRE(saved >= 0);
    REQUIRE(freopen(path.c_str(), "w", stderr) != nullptr);
    {
        helix::ScopeExit restore([&] {
            fflush(stderr);
            dup2(saved, fileno(stderr));
            close(saved);
        });
        fn();
    }
    std::ifstream in(path);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::filesystem::remove(path);
    return text;
}

} // namespace

TEST_CASE("warn_if_binary_stale prints to stderr only for a stale tree, unless opted out",
          "[stale_binary]") {
    struct Row {
        const char* script;
        const char* opt_out;
        bool warns;
    };
    const Row row = GENERATE(values<Row>({
        {"echo \"$1 edited\"", nullptr, true},
        {"echo \"$1 clean\"", nullptr, false},  // the tree matches the stamp
        {"echo noise; exit 1", nullptr, false}, // no measurement
        {"echo \"$1 edited\"", "1", false},
    }));
    CAPTURE(row.script, row.warns);
    FakeTreeStampDir dir(row.script);
    helix::ScopedEnv env("HELIX_TESTS_NO_STALE_CHECK", row.opt_out);
    const std::string err = capture_stderr([] { warn_if_binary_stale("helix-tests", kBuilt); });
    CHECK((err.find("WARNING: helix-tests is stale") != std::string::npos) == row.warns);
    CHECK(err.empty() == !row.warns);
}

// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_data_root_resolver.cpp
 * @brief Tests for data root resolution logic
 *
 * Verifies that the binary can correctly find its data root (the directory
 * containing ui_xml/) from various deployment layouts:
 *   - Dev builds:   /project/build/bin/helix-screen → /project
 *   - Deployed:     /home/pi/helixscreen/bin/helix-screen → /home/pi/helixscreen
 *   - Wrong CWD:    Binary launched from / but data root exists at exe parent
 */

#include "../../test_helpers/install_tree_fixture.h"
#include "../../test_helpers/scoped_board.h"
#include "../../test_helpers/scoped_env.h"
#include "core/data_root_resolver.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <unistd.h>

#include "../../catch_amalgamated.hpp"

namespace fs = std::filesystem;

/**
 * @brief A temporary directory, removed after the test
 */
class DataRootFixture {
  protected:
    fs::path temp_root;

    DataRootFixture() {
        temp_root = fs::temp_directory_path() / ("test_data_root_" + std::to_string(getpid()));
        fs::remove_all(temp_root);
        fs::create_directories(temp_root);
    }

    ~DataRootFixture() {
        fs::remove_all(temp_root);
    }
};

TEST_CASE("writable_path is the config dir joined with the relpath", "[data_root][writable_path]") {
    helix::ScopedEnv g("HELIX_CONFIG_DIR", nullptr);
    CHECK(helix::writable_path("settings.json") == "config/settings.json");

    setenv("HELIX_CONFIG_DIR", "/var/lib/helixscreen", 1);
    CHECK(helix::writable_path("custom_images/foo.png") ==
          "/var/lib/helixscreen/custom_images/foo.png");

    setenv("HELIX_CONFIG_DIR", "/etc/klipper/config/helixscreen/", 1);
    CHECK(helix::writable_path("settings.json") == "/etc/klipper/config/helixscreen/settings.json");
}

// resolve_install_root: the install tree, wherever the binary is launched from

TEST_CASE("resolve_install_root finds a PAXX package launched through its bind mount",
          "[data_root][install_root]") {
    helix::test::InstallTreeFixture tree;
    helix::test::ScopedBoard u1(helix::board::Board::SnapmakerU1);
    const fs::path gui = tree.make_paxx_bind_mount("1.1.0");

    // /usr/bin/gui strips to /usr, which is no install tree; the package dir is.
    CHECK(helix::board::resolve_install_root(gui.string(), tree.root) ==
          tree.root + "/oem/apps/helixscreen/latest");
}

// ============================================================================
// invoked_exe_path: the dev tree behind a symlinked build/ directory
// ============================================================================

TEST_CASE_METHOD(DataRootFixture,
                 "invoked path finds a dev tree whose build/ is a symlink the real path misses",
                 "[data_root][invoked_path]") {
    fs::path project = temp_root / "worktree";
    fs::create_directories(project / "ui_xml");
    fs::path scratch = temp_root / "scratch" / "worktree";
    fs::create_directories(scratch / "bin");
    std::ofstream(scratch / "bin" / "helix-screen").put('x');
    fs::create_directory_symlink(scratch, project / "build");

    const std::string real = fs::canonical(project / "build" / "bin" / "helix-screen").string();
    REQUIRE(helix::resolve_data_root_from_exe(real).empty());

    SECTION("relative argv[0] from inside the tree") {
        const std::string invoked =
            helix::invoked_exe_path("./build/bin/helix-screen", project.string());
        CHECK(invoked == project.string() + "/build/bin/helix-screen");
        CHECK(helix::resolve_data_root_from_exe(invoked) == project.string());
    }
    SECTION("absolute argv[0] from anywhere") {
        const std::string argv0 = (project / "build" / "bin" / "helix-screen").string();
        CHECK(helix::invoked_exe_path(argv0, "/tmp") == argv0);
        CHECK(helix::resolve_data_root_from_exe(helix::invoked_exe_path(argv0, "/tmp")) ==
              project.string());
    }
}

TEST_CASE("invoked_exe_path: relative argv[0] joins the startup cwd", "[data_root][invoked_path]") {
    CHECK(helix::invoked_exe_path("../wt/build/bin/helix-screen", "/home/me/src") ==
          "/home/me/src/../wt/build/bin/helix-screen");
    CHECK(helix::invoked_exe_path("bin/helix-screen", "/") == "/bin/helix-screen");
}

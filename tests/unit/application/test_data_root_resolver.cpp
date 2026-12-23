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
#include <utility>
#include <vector>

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

TEST_CASE_METHOD(DataRootFixture, "is_valid_data_root wants a ui_xml/ directory",
                 "[data_root][validation]") {
    fs::create_directories(temp_root / "valid" / "ui_xml");
    fs::create_directories(temp_root / "no_xml");
    fs::create_directories(temp_root / "file_not_dir");
    std::ofstream(temp_root / "file_not_dir" / "ui_xml") << "not a directory";

    const std::pair<std::string, bool> rows[] = {
        {(temp_root / "valid").string(), true},
        {(temp_root / "no_xml").string(), false},
        {(temp_root / "file_not_dir").string(), false},
        {"/nonexistent/path/that/does/not/exist", false},
        {"", false},
    };
    for (const auto& [path, valid] : rows) {
        CAPTURE(path);
        CHECK(helix::is_valid_data_root(path) == valid);
    }
}

TEST_CASE_METHOD(DataRootFixture, "resolve: the data root is found from the exe's bin directory",
                 "[data_root][resolve]") {
    struct Row {
        const char* name;
        const char* exe;               // under the row's own root
        std::vector<const char*> dirs; // directories to create there
        const char* root;              // expected root under it, nullptr: none
    };
    const Row rows[] = {
        {"deployed /bin", "app/bin/helix-screen", {"app/ui_xml"}, "app"},
        {"dev /build/bin, preferred over /bin",
         "app/build/bin/helix-screen",
         {"app/ui_xml", "app/bin"},
         "app"},
        {"no ui_xml", "app/bin/helix-screen", {"app/bin"}, nullptr},
        {"neither suffix", "weird/place/helix-screen", {"weird/ui_xml"}, nullptr},
        {"cabin is not /bin", "cabin/helix-screen", {"ui_xml"}, nullptr},
    };
    int index = 0;
    for (const Row& row : rows) {
        INFO(row.name);
        const fs::path base = temp_root / std::to_string(index++);
        for (const char* dir : row.dirs) {
            fs::create_directories(base / dir);
        }
        CHECK(helix::resolve_data_root_from_exe((base / row.exe).string()) ==
              (row.root ? (base / row.root).string() : std::string()));
    }
    CHECK(helix::resolve_data_root_from_exe("").empty());
    CHECK(helix::resolve_data_root_from_exe("helix-screen").empty());
}

TEST_CASE("the config and data dirs come from their variables, with a default",
          "[data_root][config_dir][data_dir]") {
    struct Row {
        const char* var;
        const char* value; // nullptr: unset
        const char* expected;
    };
    const Row rows[] = {
        {"HELIX_CONFIG_DIR", nullptr, "config"},
        {"HELIX_CONFIG_DIR", "", "config"},
        {"HELIX_CONFIG_DIR", "/etc/klipper/config/helixscreen", "/etc/klipper/config/helixscreen"},
        {"HELIX_DATA_DIR", nullptr, "."},
        {"HELIX_DATA_DIR", "", "."},
        {"HELIX_DATA_DIR", "/usr/share/helixscreen", "/usr/share/helixscreen"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.var, row.expected);
        helix::ScopedEnv g(row.var, row.value);
        CHECK((std::string(row.var) == "HELIX_CONFIG_DIR" ? helix::get_user_config_dir()
                                                          : helix::get_data_dir()) == row.expected);
    }
}

TEST_CASE("writable_path is the config dir joined with the relpath", "[data_root][writable_path]") {
    helix::ScopedEnv g("HELIX_CONFIG_DIR", nullptr);
    CHECK(helix::writable_path("settings.json") == "config/settings.json");

    setenv("HELIX_CONFIG_DIR", "/var/lib/helixscreen", 1);
    CHECK(helix::writable_path("custom_images/foo.png") ==
          "/var/lib/helixscreen/custom_images/foo.png");

    setenv("HELIX_CONFIG_DIR", "/etc/klipper/config/helixscreen/", 1);
    CHECK(helix::writable_path("settings.json") == "/etc/klipper/config/helixscreen/settings.json");
}

TEST_CASE_METHOD(DataRootFixture, "find_readable: the user's file, else the shipped one",
                 "[data_root][find_readable]") {
    helix::ScopedEnv cg("HELIX_CONFIG_DIR", nullptr);
    helix::ScopedEnv dg("HELIX_DATA_DIR", nullptr);

    // With neither variable set: 'config/' and './assets/config/'.
    CHECK(helix::find_readable("foo.json") == "config/foo.json");

    const auto config_dir = temp_root / "user_config";
    const auto shipped = temp_root / "ship_data" / "assets" / "config";
    fs::create_directories(config_dir);
    fs::create_directories(shipped / "presets");
    std::ofstream(config_dir / "printer_database.json") << "{\"user\":true}";
    std::ofstream(shipped / "printer_database.json") << "{\"shipped\":true}";
    std::ofstream(shipped / "presets" / "default.json") << "{}";
    setenv("HELIX_CONFIG_DIR", config_dir.c_str(), 1);
    setenv("HELIX_DATA_DIR", (temp_root / "ship_data").c_str(), 1);

    CHECK(helix::find_readable("printer_database.json") ==
          (config_dir / "printer_database.json").string());
    CHECK(helix::find_readable("presets/default.json") ==
          (shipped / "presets" / "default.json").string());
    // Neither has it: the config path, so the ENOENT names where the user would put it.
    CHECK(helix::find_readable("missing.json") == (config_dir / "missing.json").string());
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

TEST_CASE("resolve_install_root keeps an install found from the exe path",
          "[data_root][install_root]") {
    helix::test::InstallTreeFixture tree;
    helix::test::ScopedBoard u1(helix::board::Board::SnapmakerU1);
    tree.make_paxx_bind_mount("1.1.0");
    const fs::path ours = tree.make_tree("userdata/helixscreen");

    CHECK(helix::board::resolve_install_root(ours.string(), tree.root) ==
          tree.root + "/userdata/helixscreen");
}

TEST_CASE("resolve_install_root finds nothing for a bind-mounted binary on a board with no "
          "firmware package",
          "[data_root][install_root]") {
    helix::test::InstallTreeFixture tree;
    helix::test::ScopedBoard generic(helix::board::Board::Generic);
    const fs::path gui = tree.make_paxx_bind_mount("1.1.0");

    CHECK(helix::board::resolve_install_root(gui.string(), tree.root).empty());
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

TEST_CASE("invoked_exe_path: nothing to go on gives an empty path", "[data_root][invoked_path]") {
    // A bare name was found through PATH: argv[0] does not say where.
    CHECK(helix::invoked_exe_path("helix-screen", "/home/me").empty());
    CHECK(helix::invoked_exe_path("", "/home/me").empty());
    // A relative path cannot be made absolute against an unknown or relative cwd.
    CHECK(helix::invoked_exe_path("build/bin/helix-screen", "").empty());
    CHECK(helix::invoked_exe_path("build/bin/helix-screen", "relative").empty());
}

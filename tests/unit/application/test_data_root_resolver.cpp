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
#include "data_root_resolver.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <unistd.h>

#include "../../catch_amalgamated.hpp"

namespace fs = std::filesystem;

/**
 * @brief Test fixture that creates temporary directory trees
 *
 * Builds realistic directory layouts (build/bin, bin, ui_xml) in a temp dir
 * and cleans up after each test.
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

    /// Create a simulated install directory with ui_xml/ and a binary path
    fs::path make_install_layout(const std::string& name, const std::string& bin_subdir) {
        fs::path install_dir = temp_root / name;
        fs::create_directories(install_dir / "ui_xml");
        fs::create_directories(install_dir / bin_subdir);
        return install_dir;
    }

    /// Create a directory WITHOUT ui_xml/ (invalid data root)
    fs::path make_invalid_layout(const std::string& name, const std::string& bin_subdir) {
        fs::path install_dir = temp_root / name;
        fs::create_directories(install_dir / bin_subdir);
        return install_dir;
    }
};

// ============================================================================
// is_valid_data_root
// ============================================================================

TEST_CASE_METHOD(DataRootFixture, "is_valid_data_root: directory with ui_xml/ is valid",
                 "[data_root][validation]") {
    auto dir = temp_root / "valid";
    fs::create_directories(dir / "ui_xml");

    REQUIRE(helix::is_valid_data_root(dir.string()));
}

TEST_CASE_METHOD(DataRootFixture, "is_valid_data_root: directory without ui_xml/ is invalid",
                 "[data_root][validation]") {
    auto dir = temp_root / "no_xml";
    fs::create_directories(dir);

    REQUIRE_FALSE(helix::is_valid_data_root(dir.string()));
}

TEST_CASE_METHOD(DataRootFixture, "is_valid_data_root: nonexistent directory is invalid",
                 "[data_root][validation]") {
    REQUIRE_FALSE(helix::is_valid_data_root("/nonexistent/path/that/does/not/exist"));
}

TEST_CASE_METHOD(DataRootFixture, "is_valid_data_root: empty string is invalid",
                 "[data_root][validation]") {
    REQUIRE_FALSE(helix::is_valid_data_root(""));
}

TEST_CASE_METHOD(DataRootFixture, "is_valid_data_root: ui_xml as file (not dir) is invalid",
                 "[data_root][validation]") {
    auto dir = temp_root / "file_not_dir";
    fs::create_directories(dir);
    // Create ui_xml as a regular file, not a directory
    std::ofstream(dir / "ui_xml") << "not a directory";

    REQUIRE_FALSE(helix::is_valid_data_root(dir.string()));
}

// ============================================================================
// resolve_data_root_from_exe — deployed layout (/bin)
// ============================================================================

TEST_CASE_METHOD(DataRootFixture, "resolve: deployed layout strips /bin from exe path",
                 "[data_root][resolve]") {
    // Simulates: /home/pi/helixscreen/bin/helix-screen
    auto install = make_install_layout("deployed", "bin");
    std::string exe = (install / "bin" / "helix-screen").string();

    std::string result = helix::resolve_data_root_from_exe(exe);
    REQUIRE(result == install.string());
}

TEST_CASE_METHOD(DataRootFixture, "resolve: deployed layout with different binary name",
                 "[data_root][resolve]") {
    auto install = make_install_layout("deployed2", "bin");
    std::string exe = (install / "bin" / "my-custom-binary").string();

    std::string result = helix::resolve_data_root_from_exe(exe);
    REQUIRE(result == install.string());
}

// ============================================================================
// resolve_data_root_from_exe — dev layout (/build/bin)
// ============================================================================

TEST_CASE_METHOD(DataRootFixture, "resolve: dev layout strips /build/bin from exe path",
                 "[data_root][resolve]") {
    // Simulates: /path/to/project/build/bin/helix-screen
    auto install = make_install_layout("devbuild", "build/bin");
    std::string exe = (install / "build" / "bin" / "helix-screen").string();

    std::string result = helix::resolve_data_root_from_exe(exe);
    REQUIRE(result == install.string());
}

TEST_CASE_METHOD(DataRootFixture, "resolve: /build/bin preferred over /bin when both valid",
                 "[data_root][resolve]") {
    // A dev project has both build/bin AND bin - /build/bin should win
    auto install = make_install_layout("both", "build/bin");
    fs::create_directories(install / "bin"); // also has /bin
    std::string exe = (install / "build" / "bin" / "helix-screen").string();

    std::string result = helix::resolve_data_root_from_exe(exe);
    // Should resolve to the project root (stripping /build/bin)
    REQUIRE(result == install.string());
}

// ============================================================================
// resolve_data_root_from_exe — failure cases
// ============================================================================

TEST_CASE_METHOD(DataRootFixture, "resolve: returns empty when ui_xml missing",
                 "[data_root][resolve]") {
    // Binary exists in /bin but parent has no ui_xml/
    auto install = make_invalid_layout("no_assets", "bin");
    std::string exe = (install / "bin" / "helix-screen").string();

    std::string result = helix::resolve_data_root_from_exe(exe);
    REQUIRE(result.empty());
}

TEST_CASE_METHOD(DataRootFixture, "resolve: returns empty for empty path", "[data_root][resolve]") {
    REQUIRE(helix::resolve_data_root_from_exe("").empty());
}

TEST_CASE_METHOD(DataRootFixture, "resolve: returns empty for path without slashes",
                 "[data_root][resolve]") {
    REQUIRE(helix::resolve_data_root_from_exe("helix-screen").empty());
}

TEST_CASE_METHOD(DataRootFixture, "resolve: returns empty for unknown directory layout",
                 "[data_root][resolve]") {
    // Binary in /opt/weird/place/helix-screen — no /bin or /build/bin suffix
    auto dir = temp_root / "weird" / "place";
    fs::create_directories(dir);
    // Even if parent has ui_xml, path doesn't end in /bin or /build/bin
    fs::create_directories(temp_root / "weird" / "ui_xml");
    std::string exe = (dir / "helix-screen").string();

    std::string result = helix::resolve_data_root_from_exe(exe);
    REQUIRE(result.empty());
}

TEST_CASE_METHOD(DataRootFixture, "resolve: /bin suffix only matches at path boundary",
                 "[data_root][resolve]") {
    // Path like /home/pi/cabin/helix-screen should NOT match /bin
    auto dir = temp_root / "cabin";
    fs::create_directories(dir);
    fs::create_directories(temp_root / "ui_xml"); // parent is valid
    std::string exe = (dir / "helix-screen").string();

    std::string result = helix::resolve_data_root_from_exe(exe);
    // "cabin" doesn't end with "/bin", so no match
    REQUIRE(result.empty());
}

TEST_CASE_METHOD(DataRootFixture, "resolve: deep nested deploy path works",
                 "[data_root][resolve]") {
    // /opt/printers/voron/helixscreen/bin/helix-screen
    auto install = make_install_layout("opt/printers/voron/helixscreen", "bin");
    std::string exe = (install / "bin" / "helix-screen").string();

    std::string result = helix::resolve_data_root_from_exe(exe);
    REQUIRE(result == install.string());
}

// ============================================================================
// get_user_config_dir() — HELIX_CONFIG_DIR override
// ============================================================================

TEST_CASE("get_user_config_dir: returns HELIX_CONFIG_DIR when set", "[data_root][config_dir]") {
    helix::ScopedEnv g("HELIX_CONFIG_DIR", nullptr);
    setenv("HELIX_CONFIG_DIR", "/etc/klipper/config/helixscreen", 1);

    REQUIRE(helix::get_user_config_dir() == "/etc/klipper/config/helixscreen");
}

TEST_CASE("get_user_config_dir: returns 'config' when env not set", "[data_root][config_dir]") {
    helix::ScopedEnv g("HELIX_CONFIG_DIR", nullptr);
    // Guard already unset it.

    REQUIRE(helix::get_user_config_dir() == "config");
}

TEST_CASE("get_user_config_dir: returns 'config' when env is empty", "[data_root][config_dir]") {
    helix::ScopedEnv g("HELIX_CONFIG_DIR", nullptr);
    setenv("HELIX_CONFIG_DIR", "", 1);

    REQUIRE(helix::get_user_config_dir() == "config");
}

// ============================================================================
// get_data_dir() — HELIX_DATA_DIR override + fallback
// ============================================================================

TEST_CASE("get_data_dir: returns HELIX_DATA_DIR when set", "[data_root][data_dir]") {
    helix::ScopedEnv g("HELIX_DATA_DIR", nullptr);
    setenv("HELIX_DATA_DIR", "/usr/share/helixscreen", 1);

    REQUIRE(helix::get_data_dir() == "/usr/share/helixscreen");
}

TEST_CASE("get_data_dir: returns '.' when env not set", "[data_root][data_dir]") {
    helix::ScopedEnv g("HELIX_DATA_DIR", nullptr);

    REQUIRE(helix::get_data_dir() == ".");
}

TEST_CASE("get_data_dir: returns '.' when env is empty", "[data_root][data_dir]") {
    helix::ScopedEnv g("HELIX_DATA_DIR", nullptr);
    setenv("HELIX_DATA_DIR", "", 1);

    REQUIRE(helix::get_data_dir() == ".");
}

// ============================================================================
// writable_path(relpath) — always config_dir/relpath
// ============================================================================

TEST_CASE("writable_path: joins HELIX_CONFIG_DIR with relpath", "[data_root][writable_path]") {
    helix::ScopedEnv g("HELIX_CONFIG_DIR", nullptr);
    setenv("HELIX_CONFIG_DIR", "/etc/klipper/config/helixscreen", 1);

    REQUIRE(helix::writable_path("settings.json") ==
            "/etc/klipper/config/helixscreen/settings.json");
}

TEST_CASE("writable_path: defaults to 'config/relpath' when env not set",
          "[data_root][writable_path]") {
    helix::ScopedEnv g("HELIX_CONFIG_DIR", nullptr);

    REQUIRE(helix::writable_path("settings.json") == "config/settings.json");
}

TEST_CASE("writable_path: handles nested relpaths", "[data_root][writable_path]") {
    helix::ScopedEnv g("HELIX_CONFIG_DIR", nullptr);
    setenv("HELIX_CONFIG_DIR", "/var/lib/helixscreen", 1);

    REQUIRE(helix::writable_path("custom_images/foo.png") ==
            "/var/lib/helixscreen/custom_images/foo.png");
}

TEST_CASE("writable_path: strips trailing slash from env", "[data_root][writable_path]") {
    helix::ScopedEnv g("HELIX_CONFIG_DIR", nullptr);
    setenv("HELIX_CONFIG_DIR", "/etc/klipper/config/helixscreen/", 1);

    REQUIRE(helix::writable_path("settings.json") ==
            "/etc/klipper/config/helixscreen/settings.json");
}

// ============================================================================
// find_readable(relpath) — config_dir/relpath if exists, else
//                          data_dir/assets/config/relpath
// ============================================================================

TEST_CASE_METHOD(DataRootFixture, "find_readable: returns config_dir path when file exists there",
                 "[data_root][find_readable]") {
    helix::ScopedEnv cg("HELIX_CONFIG_DIR", nullptr);
    helix::ScopedEnv dg("HELIX_DATA_DIR", nullptr);

    auto config_dir = temp_root / "user_config";
    auto data_dir = temp_root / "ship_data";
    fs::create_directories(config_dir);
    fs::create_directories(data_dir / "assets" / "config");
    std::ofstream(config_dir / "printer_database.json") << "{\"user\":true}";
    std::ofstream(data_dir / "assets" / "config" / "printer_database.json") << "{\"shipped\":true}";

    setenv("HELIX_CONFIG_DIR", config_dir.c_str(), 1);
    setenv("HELIX_DATA_DIR", data_dir.c_str(), 1);

    std::string p = helix::find_readable("printer_database.json");
    REQUIRE(p == (config_dir / "printer_database.json").string());
}

TEST_CASE_METHOD(DataRootFixture,
                 "find_readable: falls back to data_dir/assets/config when missing in config_dir",
                 "[data_root][find_readable]") {
    helix::ScopedEnv cg("HELIX_CONFIG_DIR", nullptr);
    helix::ScopedEnv dg("HELIX_DATA_DIR", nullptr);

    auto config_dir = temp_root / "user_config";
    auto data_dir = temp_root / "ship_data";
    fs::create_directories(config_dir);
    fs::create_directories(data_dir / "assets" / "config");
    std::ofstream(data_dir / "assets" / "config" / "printer_database.json") << "{\"shipped\":true}";

    setenv("HELIX_CONFIG_DIR", config_dir.c_str(), 1);
    setenv("HELIX_DATA_DIR", data_dir.c_str(), 1);

    std::string p = helix::find_readable("printer_database.json");
    REQUIRE(p == (data_dir / "assets" / "config" / "printer_database.json").string());
}

TEST_CASE_METHOD(DataRootFixture,
                 "find_readable: returns config_dir path when neither location has the file",
                 "[data_root][find_readable]") {
    helix::ScopedEnv cg("HELIX_CONFIG_DIR", nullptr);
    helix::ScopedEnv dg("HELIX_DATA_DIR", nullptr);

    auto config_dir = temp_root / "user_config";
    auto data_dir = temp_root / "ship_data";
    fs::create_directories(config_dir);
    fs::create_directories(data_dir / "assets" / "config");

    setenv("HELIX_CONFIG_DIR", config_dir.c_str(), 1);
    setenv("HELIX_DATA_DIR", data_dir.c_str(), 1);

    // Neither location has the file. find_readable returns the config_dir
    // path so caller hits ENOENT at the expected user-visible location
    // (better error messages than reporting the seed-dir path).
    std::string p = helix::find_readable("missing.json");
    REQUIRE(p == (config_dir / "missing.json").string());
}

TEST_CASE_METHOD(DataRootFixture, "find_readable: works with nested relpaths",
                 "[data_root][find_readable]") {
    helix::ScopedEnv cg("HELIX_CONFIG_DIR", nullptr);
    helix::ScopedEnv dg("HELIX_DATA_DIR", nullptr);

    auto config_dir = temp_root / "user_config";
    auto data_dir = temp_root / "ship_data";
    fs::create_directories(config_dir);
    fs::create_directories(data_dir / "assets" / "config" / "presets");
    std::ofstream(data_dir / "assets" / "config" / "presets" / "default.json") << "{}";

    setenv("HELIX_CONFIG_DIR", config_dir.c_str(), 1);
    setenv("HELIX_DATA_DIR", data_dir.c_str(), 1);

    std::string p = helix::find_readable("presets/default.json");
    REQUIRE(p == (data_dir / "assets" / "config" / "presets" / "default.json").string());
}

TEST_CASE_METHOD(DataRootFixture,
                 "find_readable: with no env vars, uses 'config/' and './assets/config/'",
                 "[data_root][find_readable]") {
    helix::ScopedEnv cg("HELIX_CONFIG_DIR", nullptr);
    helix::ScopedEnv dg("HELIX_DATA_DIR", nullptr);
    // Neither env set — get_user_config_dir() returns "config",
    // get_data_dir() returns ".". Tarball-install case: cwd is data root.

    // Without setting up files, just verify the path computation:
    // missing → config_dir/relpath = "config/foo.json"
    std::string p = helix::find_readable("foo.json");
    REQUIRE(p == "config/foo.json");
}

// ============================================================================
// resolve_install_root: the install tree, wherever the binary is launched from
// ============================================================================

TEST_CASE("resolve_install_root finds a PAXX package launched through its bind mount",
          "[data_root][install_root]") {
    helix::test::InstallTreeFixture tree;
    helix::test::ScopedBoard u1(helix::board::Board::SnapmakerU1);
    const fs::path gui = tree.make_paxx_bind_mount("1.1.0");

    // /usr/bin/gui strips to /usr, which is no install tree; the package dir is.
    CHECK(helix::resolve_install_root(gui.string(), tree.root) ==
          tree.root + "/oem/apps/helixscreen/latest");
}

TEST_CASE("resolve_install_root keeps an install found from the exe path",
          "[data_root][install_root]") {
    helix::test::InstallTreeFixture tree;
    helix::test::ScopedBoard u1(helix::board::Board::SnapmakerU1);
    tree.make_paxx_bind_mount("1.1.0");
    const fs::path ours = tree.make_tree("userdata/helixscreen");

    CHECK(helix::resolve_install_root(ours.string(), tree.root) ==
          tree.root + "/userdata/helixscreen");
}

TEST_CASE("resolve_install_root finds nothing for a bind-mounted binary on a board with no "
          "firmware package",
          "[data_root][install_root]") {
    helix::test::InstallTreeFixture tree;
    helix::test::ScopedBoard generic(helix::board::Board::Generic);
    const fs::path gui = tree.make_paxx_bind_mount("1.1.0");

    CHECK(helix::resolve_install_root(gui.string(), tree.root).empty());
}

TEST_CASE("chdir_to_install_root leaves a deleted working directory for the install root",
          "[data_root][install_root]") {
    helix::test::InstallTreeFixture tree;
    const fs::path exe = tree.make_tree("opt/helixscreen");
    const fs::path install = exe.parent_path().parent_path();

    // The cwd a watchdog is left with after an update deletes the tree it started in.
    const fs::path stale = tree.make_tree("opt/helixscreen.old").parent_path().parent_path();
    const fs::path original = fs::current_path();
    REQUIRE(chdir(stale.c_str()) == 0);
    fs::remove_all(stale);

    const std::string entered = helix::chdir_to_install_root(exe.string());
    char buf[4096];
    const char* cwd = getcwd(buf, sizeof(buf));
    const std::string now = cwd ? cwd : "";
    REQUIRE(chdir(original.c_str()) == 0);

    CHECK(entered == install.string());
    CHECK(fs::equivalent(now, install));
}

TEST_CASE("chdir_to_install_root changes nothing when no install tree is found",
          "[data_root][install_root]") {
    const fs::path before = fs::current_path();
    CHECK(helix::chdir_to_install_root("/nonexistent/bin/helix-screen").empty());
    CHECK(helix::chdir_to_install_root("relative/bin/helix-screen").empty());
    CHECK(fs::current_path() == before);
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

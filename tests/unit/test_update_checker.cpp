// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_update_checker.cpp
 * @brief TDD tests for UpdateChecker service
 *
 * These tests define the expected interface and behavior of UpdateChecker
 * before implementation exists. Tests are structured to:
 *
 * 1. Run currently (version comparison, JSON parsing) - validates existing utils
 * 2. Fail to compile once update_checker.h is included - drives interface design
 * 3. Pass after full implementation - validates implementation correctness
 *
 * Test categories:
 * - Version comparison for update detection
 * - GitHub release JSON parsing
 * - Error handling (network, parse, invalid data)
 * - Status enum transitions
 */

#include "../fake_moonraker_client.h"
#include "../helix_test_fixture.h"
#include "../test_helpers/live_thread_count.h"
#include "../test_helpers/sanitizer_build.h"
#include "../test_helpers/scoped_board.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/scoped_update_urls.h"
#include "../test_helpers/unique_temp_dir.h"
#include "../test_helpers/update_checker_test_access.h"
#include "../test_helpers/update_queue_test_access.h"
#include "app_constants.h"
#include "config.h"
#include "lvgl.h"
#include "platform_info.h"
#include "platform_table.h"
#include "printer_print_state.h"
#include "runtime_config.h"
#include "system/update_rollback.h"
#include "version.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <mutex>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::version;
using json = nlohmann::json;

// ============================================================================
// Helper Functions for UpdateChecker Logic
// ============================================================================

namespace {

/**
 * @brief One GitHub release asset entry, as the API serves it
 *
 * Asset selection keys off the name, so the url and size only need to be
 * present and distinguishable.
 */
std::string asset_json(const std::string& name) {
    return R"({"name": ")" + name + R"(", "browser_download_url": "https://x/)" + name +
           R"(", "size": 123})";
}

/**
 * @brief The tarball name a release publishes for this build's platform
 */
std::string platform_tarball(const std::string& version) {
    return "helixscreen-" + helix::platform::current_key() + "-v" + version + ".tar.gz";
}

/// True once @p pid is gone, or is a zombie waiting for whichever ancestor reaps
/// orphans here (init, or a subreaper above the test runner). Polls for @p budget.
bool wait_until_dead(pid_t pid, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    for (;;) {
        if (kill(pid, 0) != 0 && errno == ESRCH) {
            return true;
        }
        std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
        std::string pid_field, comm, state;
        stat >> pid_field >> comm >> state;
        if (state == "Z") {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

/// True once the forked child @p pid has exec'd and its command line names @p script.
bool wait_until_runs(pid_t pid, const std::string& script, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    for (;;) {
        std::ifstream cmdline("/proc/" + std::to_string(pid) + "/cmdline");
        const std::string args((std::istreambuf_iterator<char>(cmdline)),
                               std::istreambuf_iterator<char>());
        if (args.find(script) != std::string::npos) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

} // anonymous namespace

// ============================================================================
// Version Parsing Behind Update Detection
// ============================================================================

TEST_CASE("Self-restart sentinel creates a missing fallback dir", "[update_checker][sentinel]") {
    namespace fs = std::filesystem;
    const std::string prev = helix::app_constants::update::detail::backup_fallback_dir_ref();
    const fs::path root =
        fs::temp_directory_path() / ("helix-sentinel-" + std::to_string(getpid()));
    const fs::path dir = root / ".helixscreen";
    fs::remove_all(root);
    helix::app_constants::update::detail::backup_fallback_dir_ref() = dir.string();

    CHECK(UpdateChecker::write_self_restart_sentinel());
    CHECK(fs::exists(dir / "self_restart_sentinel"));

    helix::app_constants::update::detail::backup_fallback_dir_ref() = prev;
    fs::remove_all(root);
}

TEST_CASE("The self-restart sentinel lives where the update unit and the launcher look",
          "[update_checker][sentinel]") {
    std::string src = __FILE__;
    const auto pos = src.rfind("/tests/unit/");
    const std::string repo = pos == std::string::npos ? "." : src.substr(0, pos);
    auto read = [&](const std::string& rel) {
        std::ifstream in(repo + "/" + rel);
        REQUIRE(in);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };

    // Both readers name the directory beside the install, never the app's $HOME:
    // the install can live outside it (/opt, /usr/data) with $HOME read-only.
    CHECK(read("config/helixscreen-update.service")
              .find("\"@@INSTALL_PARENT@@/.helixscreen/self_restart_sentinel\"") !=
          std::string::npos);
    CHECK(read("scripts/helix-launcher.sh")
              .find("\"$(dirname \"${INSTALL_DIR}\")/.helixscreen/self_restart_sentinel\"") !=
          std::string::npos);

    const std::string fallback = helix::app_constants::update::backup_fallback_dir();
    using Dirs = std::vector<std::string>;
    CHECK(UpdateChecker::self_restart_sentinel_dirs("/opt/helixscreen") ==
          Dirs{"/opt/.helixscreen", fallback});
    CHECK(UpdateChecker::self_restart_sentinel_dirs("") == Dirs{fallback});
}

TEST_CASE("Every self-restart sentinel caller uses both directories",
          "[update_checker][sentinel]") {
    namespace fs = std::filesystem;
    const fs::path root =
        fs::temp_directory_path() / ("helix-sentinel-both-" + std::to_string(getpid()));
    fs::remove_all(root);
    const fs::path beside = root / "opt" / ".helixscreen" / "self_restart_sentinel";
    const fs::path home = root / "home" / ".helixscreen" / "self_restart_sentinel";
    const std::string prev = helix::app_constants::update::detail::backup_fallback_dir_ref();
    helix::app_constants::update::detail::backup_fallback_dir_ref() = home.parent_path().string();
    helix::update::detail::sentinel_install_root_ref() = (root / "opt" / "helixscreen").string();
    auto aged = [](const fs::path& p, int pid) {
        fs::create_directories(p.parent_path());
        {
            std::ofstream out(p);
            if (pid > 0)
                out << pid << "\n";
        }
        fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::seconds(60));
    };

    REQUIRE(UpdateChecker::write_self_restart_sentinel());
    CHECK(fs::exists(beside));
    CHECK(fs::exists(home));
    UpdateChecker::settle_self_restart_sentinel(false);
    CHECK_FALSE(fs::exists(beside));
    CHECK_FALSE(fs::exists(home));

    // Each directory alone is read: an install.sh named in either keeps the
    // sentinels, and an aged one in either is removed on connect.
    for (const fs::path& only : {beside, home}) {
        const fs::path script = root / "install.sh";
        { std::ofstream(script) << "#!/bin/sh\nsleep 30\n"; }
        const pid_t installer = fork();
        if (installer == 0) {
            execl("/bin/sh", "sh", script.c_str(), static_cast<char*>(nullptr));
            _exit(127);
        }
        REQUIRE(installer > 0);
        if (!wait_until_runs(installer, script.string(), std::chrono::seconds(5))) {
            kill(installer, SIGKILL);
            waitpid(installer, nullptr, 0);
            FAIL("the stand-in installer did not start within 5s");
        }
        aged(only, installer);
        CHECK(UpdateChecker::sentinel_installer_running());
        kill(installer, SIGKILL);
        waitpid(installer, nullptr, 0);

        aged(only, 0);
        helix::test::FakeMoonrakerClient client;
        UpdateChecker::instance().settle_sentinel_after_connect(client);
        CHECK_FALSE(fs::exists(only));
        CHECK(client.rpc_count("machine.update.refresh") == 1);
    }

    helix::update::detail::sentinel_install_root_ref().clear();
    helix::app_constants::update::detail::backup_fallback_dir_ref() = prev;
    fs::remove_all(root);
}

TEST_CASE("The install-time sentinel stays only for an install that succeeded",
          "[update_checker][sentinel]") {
    namespace fs = std::filesystem;
    const std::string prev = helix::app_constants::update::detail::backup_fallback_dir_ref();
    const fs::path root =
        fs::temp_directory_path() / ("helix-sentinel-settle-" + std::to_string(getpid()));
    const fs::path dir = root / ".helixscreen";
    fs::remove_all(root);
    helix::app_constants::update::detail::backup_fallback_dir_ref() = dir.string();

    // Written before install.sh runs; a successful install restarts next.
    REQUIRE(UpdateChecker::write_self_restart_sentinel());
    UpdateChecker::settle_self_restart_sentinel(true);
    CHECK(fs::exists(dir / "self_restart_sentinel"));

    // A failed install (or fork) restarts nothing, so the sentinel goes.
    UpdateChecker::settle_self_restart_sentinel(false);
    CHECK_FALSE(fs::exists(dir / "self_restart_sentinel"));

    helix::app_constants::update::detail::backup_fallback_dir_ref() = prev;
    fs::remove_all(root);
}

TEST_CASE("The sentinel names install.sh and is kept only while it runs",
          "[update_checker][sentinel]") {
    namespace fs = std::filesystem;
    const std::string prev = helix::app_constants::update::detail::backup_fallback_dir_ref();
    const fs::path root =
        fs::temp_directory_path() / ("helix-sentinel-pid-" + std::to_string(getpid()));
    const fs::path dir = root / ".helixscreen";
    fs::remove_all(root);
    fs::create_directories(root);
    helix::app_constants::update::detail::backup_fallback_dir_ref() = dir.string();

    // A stand-in installer that is still running.
    const fs::path script = root / "install.sh";
    { std::ofstream(script) << "#!/bin/sh\nsleep 30\n"; }
    const pid_t installer = fork();
    if (installer == 0) {
        execl("/bin/sh", "sh", script.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    REQUIRE(installer > 0);
    if (!wait_until_runs(installer, script.string(), std::chrono::seconds(5))) {
        kill(installer, SIGKILL);
        waitpid(installer, nullptr, 0);
        FAIL("the stand-in installer did not start within 5s");
    }

    REQUIRE(UpdateChecker::write_self_restart_sentinel(installer));
    CHECK(UpdateChecker::sentinel_installer_running());

    kill(installer, SIGKILL);
    waitpid(installer, nullptr, 0);
    CHECK_FALSE(UpdateChecker::sentinel_installer_running());

    // Written for a restart rather than an install: nothing to keep it for.
    REQUIRE(UpdateChecker::write_self_restart_sentinel());
    CHECK_FALSE(UpdateChecker::sentinel_installer_running());

    helix::app_constants::update::detail::backup_fallback_dir_ref() = prev;
    fs::remove_all(root);
}

TEST_CASE("Startup relinks the user config only on a deployed layout without a restarting service",
          "[update_checker][external_update][2147]") {
    namespace fs = std::filesystem;
    const fs::path root =
        fs::temp_directory_path() / ("helix-startup-restore-" + std::to_string(getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "bin");
    const std::string deployed = root.string();
    // A host with no service definitions: the deployed tree is the printer's install.
    const std::string host = (root / "host").string();

    SECTION("a dev tree, with no binary under <root>/bin, is never relinked") {
        CHECK_FALSE(UpdateChecker::startup_runs_restore(nullptr, deployed, host));
        CHECK_FALSE(UpdateChecker::startup_runs_restore(nullptr, "", host));
    }

    SECTION("a deployed layout") {
        { std::ofstream bin(root / "bin" / "helix-screen"); }
        // helixscreen.service sets HELIX_SERVICE_RESTARTS and runs the restore
        // itself before every start.
        CHECK_FALSE(UpdateChecker::startup_runs_restore("1", deployed, host));
        // SysV, procd and an unsupervised run: the watchdog starts the new binary
        // directly, so the app runs it.
        CHECK(UpdateChecker::startup_runs_restore(nullptr, deployed, host));
        CHECK(UpdateChecker::startup_runs_restore("", deployed, host));
    }

    SECTION("a directory named bin/helix-screen is not a deployed binary") {
        fs::create_directories(root / "bin" / "helix-screen");
        CHECK_FALSE(UpdateChecker::startup_runs_restore(nullptr, deployed, host));
    }

    fs::remove_all(root);
}

TEST_CASE("Startup leaves the printer's config to the install its service starts",
          "[update_checker][external_update][side_install]") {
    namespace fs = std::filesystem;
    const fs::path host = helix::test::unique_temp_dir("helix-side-install");
    const auto install = [&](const char* dir) {
        fs::create_directories(host.string() + dir + "/bin");
        std::ofstream(host.string() + dir + "/bin/helix-screen") << "";
        return host.string() + dir;
    };
    const std::string installed = install("/home/biqu/helixscreen");
    const std::string beside = install("/home/biqu/helixscreen-pf3d");
    fs::create_directories(host / "etc/init.d");
    std::ofstream(host / "etc/init.d/S99helixscreen")
        << "#!/bin/sh\nDAEMON_DIR=\"/home/biqu/helixscreen\"\n";

    // A copy run by hand beside the installed app: no restarting service, and
    // still no relink of its config onto the installed app's files.
    CHECK_FALSE(UpdateChecker::startup_runs_restore(nullptr, beside, host.string()));
    // The installed app after an update, started by the watchdog, still relinks.
    CHECK(UpdateChecker::startup_runs_restore(nullptr, installed, host.string()));

    fs::remove_all(host);
}

TEST_CASE("run_restore_user_config runs the root's script and is bounded",
          "[update_checker][external_update][2147]") {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("helix-restore-" + std::to_string(getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "config");
    const fs::path script = root / "config" / "restore-user-config.sh";
    const fs::path ran = root / "ran";

    SECTION("a missing script is reported, not run") {
        CHECK(UpdateChecker::run_restore_user_config(root.string()) == -1);
        CHECK(UpdateChecker::run_restore_user_config("") == -1);
    }

    SECTION("the script runs from the install root and its exit code comes back") {
        {
            std::ofstream out(script);
            out << "touch '" << ran.string() << "'\nexit 3\n";
        }
        CHECK(UpdateChecker::run_restore_user_config(root.string()) == 3);
        CHECK(fs::exists(ran));
    }

    SECTION("a script that outlives the deadline is ended and the restart goes ahead") {
        {
            std::ofstream out(script);
            out << "exec sleep 30\n";
        }
        const auto start = std::chrono::steady_clock::now();
        CHECK(UpdateChecker::run_restore_user_config(root.string(),
                                                     std::chrono::milliseconds(200)) == -1);
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
    }

    SECTION("a timeout also ends what the script started") {
        const fs::path pidfile = root / "child.pid";
        {
            std::ofstream out(script);
            out << "sleep 30 &\necho $! > '" << pidfile.string() << "'\nwait\n";
        }
        CHECK(UpdateChecker::run_restore_user_config(root.string(),
                                                     std::chrono::milliseconds(300)) == -1);
        std::ifstream in(pidfile);
        pid_t child = 0;
        in >> child;
        REQUIRE(child > 0);
        const bool gone = wait_until_dead(child, std::chrono::seconds(2));
        if (!gone)
            kill(child, SIGKILL);
        CHECK(gone);
    }

    fs::remove_all(root);
}

// The three-way update rule lives in compare_channel_version() and is pinned
// against that shipped function at the bottom of this file. What remains here
// is the parse_version behaviour the rule is built on.
TEST_CASE("Version parsing semantics update detection rests on", "[update_checker][version]") {
    SECTION("handles v prefix in version strings") {
        // parse_version already handles v prefix
        auto v1 = parse_version("v1.0.0");
        auto v2 = parse_version("1.1.0");
        REQUIRE(v1.has_value());
        REQUIRE(v2.has_value());
        REQUIRE(*v2 > *v1);
    }

    SECTION("a pre-release ranks below the release of its triple") {
        // The updater has to offer 1.0.0 to someone running a 1.0.0 beta.
        auto beta = parse_version("1.0.0-beta");
        auto release = parse_version("1.0.0");
        REQUIRE(beta.has_value());
        REQUIRE(release.has_value());
        REQUIRE(*beta < *release);
        REQUIRE(*beta != *release);
    }
}

// ============================================================================
// GitHub Release JSON Parsing
// ============================================================================

TEST_CASE("GitHub release JSON parsing", "[update_checker][json]") {
    UpdateChecker::ReleaseInfo release;
    std::string error;

    SECTION("parses valid release JSON") {
        const std::string tarball = platform_tarball("1.2.3");
        const std::string json_str = R"({
            "tag_name": "v1.2.3",
            "body": "## What's New\n- Feature A\n- Bug fix B",
            "published_at": "2025-01-15T10:00:00Z",
            "assets": [)" + asset_json(tarball) +
                                     R"(]
        })";

        REQUIRE(helix::parse_github_release(json_str, release, error));
        REQUIRE(release.tag_name == "v1.2.3");
        REQUIRE(release.version == "1.2.3");
        REQUIRE(release.release_notes == "## What's New\n- Feature A\n- Bug fix B");
        REQUIRE(release.published_at == "2025-01-15T10:00:00Z");
        REQUIRE(release.download_url == "https://x/" + tarball);
    }

    SECTION("selects this platform's zip over its tar.gz and over other assets") {
        // A release from before the zip-only ones carries a tarball and a zip
        // per platform alongside GitHub's own source archives. The zip wins,
        // listed before or after the tarball.
        const std::string tarball = platform_tarball("2.0.0");
        const std::string zip = "helixscreen-" + helix::platform::current_key() + ".zip";
        for (const bool tar_first : {true, false}) {
            const std::string pair = tar_first ? asset_json(tarball) + "," + asset_json(zip)
                                               : asset_json(zip) + "," + asset_json(tarball);
            const std::string json_str = R"({
                "tag_name": "v2.0.0",
                "body": "Release",
                "published_at": "2025-02-01T00:00:00Z",
                "assets": [)" + asset_json("source.zip") +
                                         "," + pair + "," + asset_json("debug.log") + R"(]
            })";

            UpdateChecker::ReleaseInfo picked;
            REQUIRE(helix::parse_github_release(json_str, picked, error));
            CHECK(picked.download_url == "https://x/" + zip);
        }
    }

    SECTION("handles missing optional fields gracefully") {
        // Minimal valid JSON - only tag_name required for version
        const char* json_str = R"({
            "tag_name": "v3.0.0"
        })";

        REQUIRE(helix::parse_github_release(json_str, release, error));
        REQUIRE(release.version == "3.0.0");
        REQUIRE(release.release_notes.empty());
        REQUIRE(release.published_at.empty());
        REQUIRE(release.download_url.empty());
    }

    SECTION("a tar.gz asset field of the wrong type is read, not thrown on") {
        // Not what GitHub sends, but a JSON value can be of any type. The zip's
        // fields are read the same way above; this is the tar.gz path.
        const std::string tarball = platform_tarball("1.2.3");
        const std::string url_is_a_number = R"({
            "tag_name": "v1.2.3",
            "assets": [{"name": ")" + tarball +
                                            R"(", "browser_download_url": 42, "size": 1024}]
        })";
        // A url that is not a string reads as absent, so the asset is not picked.
        CHECK(helix::parse_github_release(url_is_a_number, release, error));
        CHECK(release.download_url.empty());

        const std::string size_is_a_number_in_a_string = R"({
            "tag_name": "v1.2.3",
            "assets": [{"name": ")" + tarball + R"(", "browser_download_url": "https://x/)" +
                                                         tarball + R"(", "size": "1024"}]
        })";
        // A size that is a numeric string reads as that number.
        REQUIRE(helix::parse_github_release(size_is_a_number_in_a_string, release, error));
        CHECK(release.download_url == "https://x/" + tarball);
        CHECK(release.download_bytes == 1024);
    }

    SECTION("handles empty assets array") {
        const char* json_str = R"({
            "tag_name": "v1.0.0",
            "body": "No binaries yet",
            "assets": []
        })";

        REQUIRE(helix::parse_github_release(json_str, release, error));
        REQUIRE(release.version == "1.0.0");
        REQUIRE(release.download_url.empty());
    }

    SECTION("handles null body field") {
        const char* json_str = R"({
            "tag_name": "v1.0.0",
            "body": null,
            "published_at": "2025-01-01T00:00:00Z"
        })";

        REQUIRE(helix::parse_github_release(json_str, release, error));
        // null should be converted to empty string by .value() default
        REQUIRE(release.release_notes.empty());
    }

    SECTION("an asset with a wrong-typed field is skipped or read as unknown") {
        // A number where the name belongs, and a string where the size belongs:
        // each reads as absent. Nothing here may throw.
        const std::string zip = "helixscreen-" + helix::platform::current_key() + ".zip";
        const std::string json_str = R"({
            "tag_name": "v1.2.3",
            "body": "Release",
            "published_at": "2025-03-01T00:00:00Z",
            "assets": [
                {"name": 404, "browser_download_url": "https://x/not-an-asset", "size": 10},
                {"name": ")" + zip + R"(", "browser_download_url": "https://x/)" +
                                     zip +
                                     R"(", "size": "big"}
            ]
        })";

        REQUIRE(helix::parse_github_release(json_str, release, error));
        CHECK(release.download_url == "https://x/" + zip);
        CHECK(release.download_bytes == 0);
    }

    SECTION("rejects malformed JSON") {
        const char* invalid_json = R"({
            "tag_name": "v1.0.0"
            "body": "missing comma"
        })";

        REQUIRE_FALSE(helix::parse_github_release(invalid_json, release, error));
        REQUIRE_FALSE(error.empty());
    }

    SECTION("rejects empty JSON object") {
        REQUIRE_FALSE(helix::parse_github_release("{}", release, error));
        REQUIRE_FALSE(error.empty());
    }

    SECTION("rejects invalid tag_name") {
        const char* json_str = R"({
            "tag_name": "not-a-version"
        })";

        REQUIRE_FALSE(helix::parse_github_release(json_str, release, error));
        REQUIRE_FALSE(error.empty());
    }

    SECTION("rejects empty string") {
        REQUIRE_FALSE(helix::parse_github_release("", release, error));
        REQUIRE_FALSE(error.empty());
    }

    SECTION("handles version without v prefix") {
        const char* json_str = R"({
            "tag_name": "1.5.0"
        })";

        REQUIRE(helix::parse_github_release(json_str, release, error));
        REQUIRE(release.tag_name == "1.5.0");
        REQUIRE(release.version == "1.5.0");
    }
}

// ============================================================================
// Release Asset Keys (prestonbrown/helixscreen#1789)
// ============================================================================

TEST_CASE("release_asset_keys gives a Creator 5 no legacy asset",
          "[update_checker][platform][1789]") {
    using helix::board::Board;
    using helix::platform::release_asset_keys;
    using Keys = std::vector<std::string>;

    CHECK(release_asset_keys("mips", Board::Creator5) == Keys{"mips"});
    CHECK(release_asset_keys("mips", Board::Creator5Pro) == Keys{"mips"});
    // The AD5X by machine id or by a layout naming no machine (Forge-X), and the K1.
    CHECK(release_asset_keys("mips", Board::Ad5x) == Keys{"mips", "ad5x"});
    CHECK(release_asset_keys("mips", Board::K1) == Keys{"mips", "k1"});
    // The armv7 build ships one package per board, so each board falls through to its own.
    CHECK(release_asset_keys("armv7", Board::Ad5m) == Keys{"armv7", "ad5m"});
    CHECK(release_asset_keys("armv7", Board::Cc1) == Keys{"armv7", "cc1"});
    // The zip an install came from: the board's package for armv7, none for a board
    // without one, and the key itself for every other build.
    using helix::platform::package_asset_key;
    CHECK(package_asset_key("armv7", Board::Ad5m) == "ad5m");
    CHECK(package_asset_key("armv7", Board::Cc1) == "cc1");
    CHECK(package_asset_key("armv7", Board::Generic).empty());
    CHECK(package_asset_key("armv7", Board::K1).empty());
    CHECK(package_asset_key("mips", Board::K1) == "mips");
    CHECK(package_asset_key("ad5m", Board::Ad5m) == "ad5m");
    // A dedicated build of a board whose legacy asset is its own key is not listed twice.
    CHECK(release_asset_keys("k1", Board::K1) == Keys{"k1"});
    CHECK(release_asset_keys("pi", Board::Generic) == Keys{"pi"});
}

TEST_CASE("The Android app has no release asset and is never refused for lacking one",
          "[update_checker][platform][android]") {
    using helix::board::Board;
    using helix::platform::release_asset_keys;

    CHECK_FALSE(helix::platform::installs_from_release_asset("android"));
    CHECK(helix::platform::installs_from_release_asset("pi"));
    CHECK(release_asset_keys("android", Board::Generic).empty());
    REQUIRE(helix::platform::find("android") != nullptr);
    CHECK(helix::platform::display_name("android") == "Android");

    // The stable manifest lists Linux zips only; an APK install reads its version.
    const std::string manifest = R"({"version": "1.0.6", "tag": "v1.0.6", "assets": {
        "pi": {"url": "https://r/pi.zip", "sha256": "pp"}}})";
    UpdateChecker::ReleaseInfo info;
    std::string error;
    REQUIRE(helix::parse_release_manifest(manifest, info, error,
                                          release_asset_keys("android", Board::Generic)));
    CHECK(info.version == "1.0.6");
    CHECK(info.download_url.empty());
    info.signature_verified = true; // as the signed manifest read marks it

    const auto android_keys = release_asset_keys("android", Board::Generic);
    CHECK(helix::release_has_build_for(info, android_keys));
    CHECK(helix::decide_check_outcome("1.0.5", info, android_keys).status ==
          UpdateChecker::Status::UpdateAvailable);
    CHECK(helix::decide_check_outcome("1.0.6", info, android_keys).status ==
          UpdateChecker::Status::UpToDate);
    // A Linux build reading the same release without its asset is still refused.
    CHECK_FALSE(helix::release_has_build_for(info, {"pi32"}));
    CHECK(helix::decide_check_outcome("1.0.5", info, {"pi32"}).status ==
          UpdateChecker::Status::Error);
}

TEST_CASE("A release asset with a wrong-typed field reads as if the field were absent",
          "[update_checker][platform][json]") {
    UpdateChecker::ReleaseInfo info;
    std::string error;
    // A zip_size that is not a number is no size: unknown, never a throw.
    const std::string manifest = R"({"version": "1.0.5", "tag": "v1.0.5", "assets": {
        "k1": {"zip_url": "https://r/k1.zip", "zip_sha256": "kk", "zip_size": "big"}}})";

    REQUIRE(helix::parse_release_manifest(manifest, info, error, {"k1"}));
    CHECK(info.download_url == "https://r/k1.zip");
    CHECK(info.download_bytes == 0);
}

TEST_CASE("A release with no asset for this board is refused, never given another board's build",
          "[update_checker][platform][json]") {
    using helix::FlashForgeMachine;
    using helix::platform::release_asset_keys;
    const auto c5_keys = release_asset_keys("mips", helix::board::Board::Creator5);

    // v1.0.5 stable shape: per-board assets only, no "mips".
    const std::string manifest = R"({"version": "1.0.5", "tag": "v1.0.5", "assets": {
        "ad5x": {"url": "https://r/ad5x.tar.gz", "sha256": "aa"},
        "k1":   {"url": "https://r/k1.tar.gz",   "sha256": "kk"}}})";
    const std::string github = R"({"tag_name": "v1.0.5", "assets": [)" +
                               asset_json("helixscreen-ad5x-v1.0.5.tar.gz") + "," +
                               asset_json("helixscreen-k1-v1.0.5.tar.gz") + R"(]})";

    UpdateChecker::ReleaseInfo from_manifest;
    UpdateChecker::ReleaseInfo from_github;
    std::string error;
    REQUIRE(helix::parse_release_manifest(manifest, from_manifest, error, c5_keys));
    REQUIRE(helix::parse_github_release(github, from_github, error, c5_keys));

    SECTION("both parsers hand back the version with no download URL") {
        CHECK(from_manifest.version == "1.0.5");
        CHECK(from_manifest.download_url.empty());
        CHECK(from_github.version == "1.0.5");
        CHECK(from_github.download_url.empty());
    }

    SECTION("the refusal names the version and the board") {
        const std::string msg = helix::no_build_message("1.0.5", "FlashForge Creator 5");
        CHECK(msg == "v1.0.5 has no build for the FlashForge Creator 5, so it can't be installed "
                     "here. Pick a channel with a newer release.");
    }

    SECTION("a check refuses a newer or older release with no asset, never a same one") {
        auto newer = helix::decide_check_outcome("1.0.4", from_manifest);
        CHECK(newer.status == UpdateChecker::Status::Error);
        auto older = helix::decide_check_outcome("1.1.0", from_github);
        CHECK(older.status == UpdateChecker::Status::Error);
        CHECK_FALSE(older.is_downgrade);
        CHECK(helix::decide_check_outcome("1.0.5", from_manifest).status ==
              UpdateChecker::Status::UpToDate);

        UpdateChecker::ReleaseInfo with_asset = from_manifest;
        with_asset.download_url = "https://r/mips.zip";
        with_asset.signature_verified = true;
        with_asset.sha256 = "mm";
        auto up = helix::decide_check_outcome("1.0.4", with_asset);
        CHECK(up.status == UpdateChecker::Status::UpdateAvailable);
        CHECK_FALSE(up.is_downgrade);
        auto down = helix::decide_check_outcome("1.1.0", with_asset);
        CHECK(down.status == UpdateChecker::Status::UpdateAvailable);
        CHECK(down.is_downgrade);
        CHECK(helix::decide_check_outcome("1.0.5", with_asset).status ==
              UpdateChecker::Status::UpToDate);
    }

    SECTION("a release that has an asset is not refused") {
        UpdateChecker::ReleaseInfo ok;
        ok.version = "1.1.0";
        ok.download_url = "https://r/mips.zip";
        CHECK(helix::release_has_build_for_this_board(ok));
        CHECK_FALSE(helix::release_has_build_for_this_board(from_manifest));
    }
}

TEST_CASE("a release with this board's legacy asset is offered normally",
          "[update_checker][platform][json]") {
    const auto keys = helix::platform::release_asset_keys("mips", helix::board::Board::K1);
    const std::string github = R"({"tag_name": "v1.0.5", "assets": [)" +
                               asset_json("helixscreen-ad5x-v1.0.5.tar.gz") + "," +
                               asset_json("helixscreen-k1-v1.0.5.tar.gz") + R"(]})";
    UpdateChecker::ReleaseInfo release;
    std::string error;
    REQUIRE(helix::parse_github_release(github, release, error, keys));

    CHECK(release.download_url.find("helixscreen-k1-v1.0.5.tar.gz") != std::string::npos);
    CHECK(helix::release_has_build_for_this_board(release));
    release.signature_verified = true; // as a signed manifest naming the same asset
    release.sha256 = "kk";
    CHECK(helix::decide_check_outcome("1.0.4", release).status ==
          UpdateChecker::Status::UpdateAvailable);
}

TEST_CASE("an armv7 build updates to its own board's package and never the other board's",
          "[update_checker][platform][json]") {
    using helix::board::Board;
    const std::string github = R"({"tag_name": "v1.2.0", "assets": [)" +
                               asset_json("helixscreen-ad5m.zip") + "," +
                               asset_json("helixscreen-cc1.zip") + R"(]})";
    // The armv7 build on each board, and the per-board builds already installed.
    for (const auto& [key, board, want] : {std::tuple{"armv7", Board::Ad5m, "helixscreen-ad5m.zip"},
                                           std::tuple{"armv7", Board::Cc1, "helixscreen-cc1.zip"},
                                           std::tuple{"ad5m", Board::Ad5m, "helixscreen-ad5m.zip"},
                                           std::tuple{"cc1", Board::Cc1, "helixscreen-cc1.zip"}}) {
        INFO("key: " << key << " board: " << helix::board::info(board).key);
        UpdateChecker::ReleaseInfo release;
        std::string error;
        REQUIRE(helix::parse_github_release(github, release, error,
                                            helix::platform::release_asset_keys(key, board)));
        CHECK(release.download_url.find(want) != std::string::npos);
    }

    // A release missing the CC1's package is no update for a CC1, and an armv7 host
    // that resolved to no board takes neither package.
    const std::string ad5m_only =
        R"({"tag_name": "v1.2.0", "assets": [)" + asset_json("helixscreen-ad5m.zip") + R"(]})";
    for (const auto board : {Board::Cc1, Board::Generic}) {
        INFO("board: " << helix::board::info(board).key);
        UpdateChecker::ReleaseInfo release;
        std::string error;
        REQUIRE(helix::parse_github_release(ad5m_only, release, error,
                                            helix::platform::release_asset_keys("armv7", board)));
        CHECK(release.download_url.empty());
    }
}

TEST_CASE("a release only GitHub announces is refused at the check, never offered for install",
          "[update_checker][signature][2235]") {
    // A printer that reaches GitHub but not the release server: the GitHub fallback finds
    // the newer release with a download for this board, but no signature vouches for it.
    const std::vector<std::string> pi{"pi"};
    UpdateChecker::ReleaseInfo github;
    std::string error;
    REQUIRE(helix::parse_github_release(R"({"tag_name": "v1.0.5", "assets": [)" +
                                            asset_json("helixscreen-pi.zip") + R"(]})",
                                        github, error, pi));
    REQUIRE_FALSE(github.download_url.empty());
    REQUIRE_FALSE(github.signature_verified);

    const auto newer = helix::decide_check_outcome("1.0.4", github, pi);
    CHECK(newer.status == UpdateChecker::Status::Error);
    CHECK(newer.refusal == helix::CheckRefusal::Unverified);
    const auto older = helix::decide_check_outcome("1.1.0", github, pi);
    CHECK(older.status == UpdateChecker::Status::Error);
    CHECK_FALSE(older.is_downgrade);
    CHECK(helix::decide_check_outcome("1.0.5", github, pi).status ==
          UpdateChecker::Status::UpToDate);

    // Signed but with no hash for the download: start_download() refuses it too.
    UpdateChecker::ReleaseInfo signed_release = github;
    signed_release.signature_verified = true;
    CHECK(helix::decide_check_outcome("1.0.4", signed_release, pi).refusal ==
          helix::CheckRefusal::Unverified);

    signed_release.sha256 = "0000000000000000000000000000000000000000000000000000000000000001";
    const auto offered = helix::decide_check_outcome("1.0.4", signed_release, pi);
    CHECK(offered.status == UpdateChecker::Status::UpdateAvailable);
    CHECK(offered.refusal == helix::CheckRefusal::None);

    SECTION("the row names the version and the unreachable release server") {
        auto& checker = UpdateChecker::instance();
        checker.clear_cache();
        checker.init();
        UpdateChecker::ReleaseInfo board_release;
        board_release.version = "99.0.0";
        board_release.tag_name = "v99.0.0";
        board_release.download_url = "https://github.com/x/helixscreen-this-board.zip";
        REQUIRE(helix::release_has_build_for_this_board(board_release));

        UpdateCheckerTestAccess::report_fetched_release(checker, board_release, "1.0.4");
        helix::ui::UpdateQueue::instance().drain();

        CHECK(lv_subject_get_int(checker.status_subject()) ==
              static_cast<int>(UpdateChecker::Status::Error));
        const std::string shown = lv_subject_get_string(checker.version_text_subject());
        CHECK(shown.find("release server") != std::string::npos);
        CHECK(shown.find("v99.0.0") != std::string::npos);
        CHECK(std::string(lv_subject_get_string(checker.new_version_subject())).empty());
        checker.clear_cache();
        checker.shutdown();
    }
}

TEST_CASE("a Creator 5 Pro is refused a release with no mips asset on the main thread",
          "[update_checker][platform][json]") {
    helix::test::ScopedBoard board(helix::board::Board::Creator5Pro);
    auto& checker = UpdateChecker::instance();
    checker.clear_cache();
    checker.init();

    // v1.0.5 stable shape: per-board assets only, no "mips".
    const std::string github = R"({"tag_name": "v1.0.5", "assets": [)" +
                               asset_json("helixscreen-ad5x-v1.0.5.tar.gz") + "," +
                               asset_json("helixscreen-k1-v1.0.5.tar.gz") + R"(]})";
    UpdateChecker::ReleaseInfo release;
    std::string error;
    REQUIRE(helix::parse_github_release(
        github, release, error,
        helix::platform::release_asset_keys("mips", helix::board::current())));
    REQUIRE(release.download_url.empty());

    // The worker's own mapping, not a hand-built report: a regression that drops the
    // release from the Error would leave the row reading a bare diagnostic.
    UpdateCheckerTestAccess::report_fetched_release(checker, release, "1.0.4");
    helix::ui::UpdateQueue::instance().drain();

    CHECK(lv_subject_get_int(checker.status_subject()) ==
          static_cast<int>(UpdateChecker::Status::Error));
    const std::string shown = lv_subject_get_string(checker.version_text_subject());
    CHECK(shown.find("no build for the FlashForge Creator 5 Pro") != std::string::npos);
    CHECK(shown.find("v1.0.5") != std::string::npos);

    // new_version names the release on offer and is cleared by any other result; an
    // error with no release attached keeps its own text.
    UpdateChecker::ReleaseInfo offered;
    offered.version = "9.9.9";
    struct Report {
        UpdateChecker::Status status;
        std::optional<UpdateChecker::ReleaseInfo> info;
        const char* error;
        const char* new_version;
    };
    const Report reports[] = {
        {UpdateChecker::Status::UpdateAvailable, offered, "", "9.9.9"},
        {UpdateChecker::Status::UpToDate, std::nullopt, "", ""},
        {UpdateChecker::Status::UpdateAvailable, offered, "", "9.9.9"},
        {UpdateChecker::Status::Error, std::nullopt, "boom", ""},
    };
    for (const Report& r : reports) {
        UpdateCheckerTestAccess::report_result(checker, r.status, r.info, r.error);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(std::string(lv_subject_get_string(checker.new_version_subject())) == r.new_version);
    }
    CHECK(std::string(lv_subject_get_string(checker.version_text_subject())).find("boom") !=
          std::string::npos);

    checker.shutdown();
}

TEST_CASE("Release manifest takes the first asset key it lists", "[update_checker][json][1789]") {
    UpdateChecker::ReleaseInfo release;
    std::string error;

    // The shape of a release cut before the unified MIPS build: per-board
    // entries only, tar.gz with no zip.
    const std::string board_only = R"({
        "version": "1.0.4", "tag": "v1.0.4",
        "assets": {
            "ad5x": {"url": "https://r/ad5x.tar.gz", "sha256": "aa", "size": 1},
            "k1":   {"url": "https://r/k1.tar.gz",   "sha256": "kk", "size": 2},
            "pi":   {"url": "https://r/pi.tar.gz",   "sha256": "pp", "size": 3}
        }
    })";

    SECTION("a MIPS build on a K1 falls back to the k1 entry") {
        REQUIRE(helix::parse_release_manifest(board_only, release, error, {"mips", "k1"}));
        CHECK(release.version == "1.0.4");
        CHECK(release.download_url == "https://r/k1.tar.gz");
        CHECK(release.sha256 == "kk");
    }

    SECTION("a MIPS build on an AD5X falls back to the ad5x entry") {
        REQUIRE(helix::parse_release_manifest(board_only, release, error, {"mips", "ad5x"}));
        CHECK(release.download_url == "https://r/ad5x.tar.gz");
        CHECK(release.sha256 == "aa");
    }

    SECTION("the unified key wins when the manifest carries it beside the aliases") {
        const std::string unified = R"({
            "version": "1.1.0-beta.8",
            "assets": {
                "k1":   {"url": "https://r/k1.tar", "sha256": "kk"},
                "mips": {"url": "https://r/mips.tar", "sha256": "mm",
                         "zip_url": "https://r/mips.zip", "zip_sha256": "mz"}
            }
        })";
        REQUIRE(helix::parse_release_manifest(unified, release, error, {"mips", "k1"}));
        CHECK(release.download_url == "https://r/mips.zip");
        CHECK(release.sha256 == "mz");
    }

    SECTION("no listed key leaves the download empty, as the GitHub parser does") {
        REQUIRE(helix::parse_release_manifest(board_only, release, error, {"mips"}));
        CHECK(release.version == "1.0.4");
        CHECK(release.download_url.empty());
    }

    SECTION("a manifest without a version is refused") {
        REQUIRE_FALSE(helix::parse_release_manifest(R"({"assets": {"k1": {"url": "u"}}})", release,
                                                    error, {"k1"}));
        CHECK(error.find("version") != std::string::npos);
    }
}

TEST_CASE("GitHub release takes the first asset key it carries", "[update_checker][json][1789]") {
    UpdateChecker::ReleaseInfo release;
    std::string error;

    const std::string board_only = R"({"tag_name": "v1.0.4", "assets": [)" +
                                   asset_json("helixscreen-ad5x-v1.0.4.tar.gz") + "," +
                                   asset_json("helixscreen-k1-v1.0.4.tar.gz") + R"(]})";

    SECTION("a MIPS build on a K1 selects the k1 tarball") {
        REQUIRE(helix::parse_github_release(board_only, release, error, {"mips", "k1"}));
        CHECK(release.download_url == "https://x/helixscreen-k1-v1.0.4.tar.gz");
    }

    SECTION("a MIPS build on an AD5X selects the ad5x tarball") {
        REQUIRE(helix::parse_github_release(board_only, release, error, {"mips", "ad5x"}));
        CHECK(release.download_url == "https://x/helixscreen-ad5x-v1.0.4.tar.gz");
    }

    SECTION("the unified key's zip beats an alias tarball listed first") {
        const std::string unified = R"({"tag_name": "v1.1.0", "assets": [)" +
                                    asset_json("helixscreen-k1-v1.1.0.tar.gz") + "," +
                                    asset_json("helixscreen-mips.zip") + R"(]})";
        REQUIRE(helix::parse_github_release(unified, release, error, {"mips", "k1"}));
        CHECK(release.download_url == "https://x/helixscreen-mips.zip");
    }

    SECTION("no matching key leaves the download empty") {
        REQUIRE(helix::parse_github_release(board_only, release, error, {"mips"}));
        CHECK(release.version == "1.0.4");
        CHECK(release.download_url.empty());
    }
}

// ============================================================================
// Version Prefix Stripping
// ============================================================================

TEST_CASE("Version prefix stripping", "[update_checker][version]") {
    SECTION("strips lowercase v") {
        REQUIRE(helix::strip_version_prefix("v1.2.3") == "1.2.3");
    }

    SECTION("strips uppercase V") {
        REQUIRE(helix::strip_version_prefix("V1.2.3") == "1.2.3");
    }

    SECTION("preserves version without prefix") {
        REQUIRE(helix::strip_version_prefix("1.2.3") == "1.2.3");
    }

    SECTION("handles empty string") {
        REQUIRE(helix::strip_version_prefix("") == "");
    }

    SECTION("handles just v") {
        REQUIRE(helix::strip_version_prefix("v") == "");
    }
}

// ============================================================================
// Error Handling Scenarios
// ============================================================================

TEST_CASE("Update checker error scenarios", "[update_checker][error]") {
    UpdateChecker::ReleaseInfo release;
    std::string error;

    SECTION("empty response body") {
        REQUIRE_FALSE(helix::parse_github_release("", release, error));
    }

    SECTION("non-JSON response") {
        REQUIRE_FALSE(
            helix::parse_github_release("<!DOCTYPE html><html>Error</html>", release, error));
    }

    SECTION("JSON array instead of object") {
        REQUIRE_FALSE(helix::parse_github_release("[1, 2, 3]", release, error));
    }

    SECTION("deeply nested invalid structure") {
        const char* json_str = R"({
            "tag_name": {"nested": "object"}
        })";

        REQUIRE_FALSE(helix::parse_github_release(json_str, release, error));
    }

    // Every rejection above has to say why: a silent false leaves the UI with
    // no message to show.
    CHECK_FALSE(error.empty());
}

// ============================================================================
// UpdateChecker Interface Tests (TO BE ENABLED)
// ============================================================================
//
// These tests define the expected UpdateChecker interface. They will fail to
// compile until update_checker.h is created. Uncomment after implementation.
//

// Interface tests for UpdateChecker - now enabled

#include "app_globals.h"
#include "core/update_queue.h"
#include "platform_info.h"
#include "platform_table.h"
#include "print_lifecycle_state.h"
#include "printer_state.h"
#include "system/update_checker.h"

using namespace helix;
TEST_CASE("UpdateChecker status enum values", "[update_checker][status]") {
    // Verify enum values exist and are distinct
    REQUIRE(static_cast<int>(UpdateChecker::Status::Idle) == 0);
    REQUIRE(static_cast<int>(UpdateChecker::Status::Checking) == 1);
    REQUIRE(static_cast<int>(UpdateChecker::Status::UpdateAvailable) == 2);
    REQUIRE(static_cast<int>(UpdateChecker::Status::UpToDate) == 3);
    REQUIRE(static_cast<int>(UpdateChecker::Status::Error) == 4);
}

TEST_CASE("UpdateChecker initial state", "[update_checker][init]") {
    auto& checker = UpdateChecker::instance();

    // Clear any state from previous tests
    checker.clear_cache();

    SECTION("starts in Idle state after clear") {
        REQUIRE(checker.get_status() == UpdateChecker::Status::Idle);
    }

    SECTION("no cached update after clear") {
        REQUIRE_FALSE(checker.has_update_available());
        REQUIRE_FALSE(checker.get_cached_update().has_value());
    }

    SECTION("no error message after clear") {
        REQUIRE(checker.get_error_message().empty());
    }
}

TEST_CASE("UpdateChecker ReleaseInfo struct", "[update_checker][release_info]") {
    UpdateChecker::ReleaseInfo info;

    SECTION("default construction has empty strings") {
        REQUIRE(info.version.empty());
        REQUIRE(info.tag_name.empty());
        REQUIRE(info.download_url.empty());
        REQUIRE(info.release_notes.empty());
        REQUIRE(info.published_at.empty());
    }

    SECTION("can assign values") {
        info.version = "1.2.3";
        info.tag_name = "v1.2.3";
        info.download_url = "https://example.com/release.tar.gz";
        info.release_notes = "Bug fixes";
        info.published_at = "2025-01-15T10:00:00Z";

        REQUIRE(info.version == "1.2.3");
        REQUIRE(info.tag_name == "v1.2.3");
    }
}

TEST_CASE("UpdateChecker cache behavior", "[update_checker][cache]") {
    auto& checker = UpdateChecker::instance();

    SECTION("clear_cache resets cached update") {
        checker.clear_cache();
        REQUIRE_FALSE(checker.get_cached_update().has_value());
        REQUIRE(checker.get_status() == UpdateChecker::Status::Idle);
    }
}

TEST_CASE("UpdateChecker lifecycle", "[update_checker][lifecycle]") {
    auto& checker = UpdateChecker::instance();

    SECTION("init is idempotent") {
        REQUIRE_NOTHROW(checker.init());
        REQUIRE_NOTHROW(checker.init());
    }

    SECTION("shutdown is idempotent") {
        REQUIRE_NOTHROW(checker.shutdown());
        REQUIRE_NOTHROW(checker.shutdown());
    }
}

// [slow]: the thread-neutrality assertion below reads a process-wide count, so
// a case sharing the fast tier's processes could start or end a thread of its
// own between the two samples. It reads the settled count and bounds it from
// above: a correctly joined libhv loop can stay listed for a moment while the
// kernel reaps it, and one sample would read that as the very leak this case
// exists to name at its source (prestonbrown/helixscreen#1212).
TEST_CASE("UpdateChecker callback is optional", "[update_checker][callback][slow]") {
    // Hermetic by construction: no real network. The dev channel reads its
    // endpoint from the root-owned update_urls.json (settings.json's copy is
    // ignored) and is exempt from the rate limiter, so pointing it at a closed
    // loopback port drives the full
    // check_for_updates -> do_check -> fetch_dev_release -> report_result cycle
    // on a fast, local, deterministic connection refusal. Hitting api.github.com
    // instead made this test slow, network-dependent, and - because libhv's
    // requests:: client spins event-loop threads on a successful TLS connection
    // that outlive the call - the one test in the suite that leaked threads
    // (prestonbrown/helixscreen#1212). The isolation listener's per-TEST_CASE
    // reset_config_singleton() wipes these config keys again for the next test;
    // the ScopedUpdateUrls guard restores the state dir itself.
    auto* config = Config::get_instance();
    config->set<int>("/update/channel", 2); // Dev
    helix::test::ScopedUpdateUrls urls("helix_dev_url", R"({"dev_url": "http://127.0.0.1:1/"})");

    auto& checker = UpdateChecker::instance();
    checker.init();
    checker.clear_cache();

    const int threads_before = helix::test::live_thread_count();
    REQUIRE(threads_before > 0);

    SECTION("nullptr callback survives the whole check cycle") {
        REQUIRE_NOTHROW(checker.check_for_updates(nullptr));

        // Wait for the worker to publish a terminal status. report_result()
        // stores status_ under the mutex BEFORE deferring to the LVGL thread,
        // so this flips as soon as the check body has run. A refused loopback
        // connect lands in ~10ms; the budget only has to exceed the request's
        // own 30s timeout so a host that silently drops (rather than refuses)
        // port 1 still reaches Error instead of flaking here.
        constexpr int kPollIterations = 8000; // 8000 * 5ms = 40s
        for (int i = 0;
             i < kPollIterations && checker.get_status() == UpdateChecker::Status::Checking; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        // Pin that the check really ran end-to-end rather than short-circuiting
        // (a future early-return in check_for_updates would otherwise silently
        // gut this test): a refused connection lands on Status::Error.
        REQUIRE(checker.get_status() == UpdateChecker::Status::Error);

        // Run the deferred completion lambda on this (main) thread. That lambda
        // is where `if (callback) callback(...)` lives — draining it is what
        // actually exercises the nullptr-callback contract. Drop that guard and
        // invoking the empty std::function throws std::bad_function_call, which
        // process_pending() swallows by design; the exception counter is what
        // makes it visible here.
        const uint32_t exceptions_before =
            helix::ui::UpdateQueueTestAccess::callback_exception_count();
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(helix::ui::UpdateQueueTestAccess::callback_exception_count() == exceptions_before);

        checker.shutdown();

        // The check must be thread-neutral. A synchronous HTTPS request through
        // libhv's requests:: client spins up event-loop threads that outlive the
        // call, and an unjoined loop later fires on freed state and crashes an
        // unrelated test (prestonbrown/helixscreen#1212).
        const int threads_added =
            helix::test::settled_live_thread_count(threads_before) - threads_before;
        CHECK(threads_added <= 0);
    }
}

// ============================================================================
// Real-World Scenario Tests
// ============================================================================

TEST_CASE("Real-world update scenarios", "[update_checker][scenarios]") {
    SECTION("typical GitHub release response") {
        // Simulates actual GitHub API response structure
        const std::string tarball = platform_tarball("1.5.0");
        const std::string github_response = R"({
            "url": "https://api.github.com/repos/prestonbrown/helixscreen/releases/12345",
            "html_url": "https://github.com/prestonbrown/helixscreen/releases/tag/v1.5.0",
            "id": 12345,
            "tag_name": "v1.5.0",
            "target_commitish": "main",
            "name": "HelixScreen v1.5.0",
            "draft": false,
            "prerelease": false,
            "created_at": "2025-01-20T08:00:00Z",
            "published_at": "2025-01-20T10:00:00Z",
            "body": "## What's New in v1.5.0\n\n### Features\n- Auto-update support\n- Improved touch calibration\n\n### Bug Fixes\n- Fixed memory leak in thumbnail cache",
            "assets": [
                {
                    "url": "https://api.github.com/repos/prestonbrown/helixscreen/releases/assets/100",
                    "id": 100,
                    "name": ")" + tarball + R"(",
                    "size": 5242880,
                    "download_count": 42,
                    "browser_download_url": "https://github.com/prestonbrown/helixscreen/releases/download/v1.5.0/)" +
                                            tarball + R"("
                },
                {
                    "url": "https://api.github.com/repos/prestonbrown/helixscreen/releases/assets/101",
                    "id": 101,
                    "name": "sha256sums.txt",
                    "size": 128,
                    "download_count": 10,
                    "browser_download_url": "https://github.com/prestonbrown/helixscreen/releases/download/v1.5.0/sha256sums.txt"
                }
            ]
        })";

        UpdateChecker::ReleaseInfo release;
        std::string error;
        REQUIRE(helix::parse_github_release(github_response, release, error));
        REQUIRE(release.version == "1.5.0");
        REQUIRE(release.tag_name == "v1.5.0");
        REQUIRE(release.download_url.find(tarball) != std::string::npos);
        REQUIRE(release.download_bytes == 5242880);
        REQUIRE(release.release_notes.find("Auto-update support") != std::string::npos);
    }
}

// ============================================================================
// Edge Cases and Boundary Conditions
// ============================================================================

TEST_CASE("Version edge cases", "[update_checker][edge]") {
    SECTION("version with build metadata") {
        // Build metadata should be ignored
        auto v1 = parse_version("1.0.0+build.123");
        auto v2 = parse_version("1.0.0+build.456");
        REQUIRE(v1.has_value());
        REQUIRE(v2.has_value());
        REQUIRE(*v1 == *v2);
    }

    SECTION("version with pre-release and build metadata") {
        auto v = parse_version("1.0.0-beta.1+sha.abc123");
        REQUIRE(v.has_value());
        REQUIRE(v->major == 1);
        REQUIRE(v->minor == 0);
        REQUIRE(v->patch == 0);
    }
}

// ============================================================================
// LVGL Subject Integration Tests
// ============================================================================

TEST_CASE("UpdateChecker subject initialization", "[update_checker][subjects]") {
    auto& checker = UpdateChecker::instance();
    checker.clear_cache();
    checker.init();

    SECTION("all subject accessors return non-null after init") {
        REQUIRE(checker.status_subject() != nullptr);
        REQUIRE(checker.version_text_subject() != nullptr);
        REQUIRE(checker.new_version_subject() != nullptr);
    }

    SECTION("integer subjects have correct initial values") {
        REQUIRE(lv_subject_get_int(checker.status_subject()) ==
                static_cast<int>(UpdateChecker::Status::Idle));
    }

    SECTION("version text starts on the current version, not blank") {
        const char* version_text = lv_subject_get_string(checker.version_text_subject());
        REQUIRE(version_text != nullptr);
        REQUIRE(std::string(version_text) == fmt::format("Version {}", HELIX_VERSION));

        const char* new_version = lv_subject_get_string(checker.new_version_subject());
        REQUIRE(new_version != nullptr);
        REQUIRE(std::string(new_version).empty());
    }

    checker.shutdown();
}

TEST_CASE("UpdateChecker subject accessors remain stable after shutdown",
          "[update_checker][subjects]") {
    auto& checker = UpdateChecker::instance();
    checker.clear_cache();
    checker.init();

    // Verify subjects exist before shutdown
    REQUIRE(checker.status_subject() != nullptr);

    checker.shutdown();

    // Accessors return member addresses, so they remain non-null even after shutdown.
    // (The subjects themselves are deinitialized, but the pointers are stable.)
    REQUIRE(checker.status_subject() != nullptr);
    REQUIRE(checker.version_text_subject() != nullptr);
    REQUIRE(checker.new_version_subject() != nullptr);
}

TEST_CASE("JSON edge cases", "[update_checker][json][edge]") {
    UpdateChecker::ReleaseInfo release;
    std::string error;

    SECTION("unicode in release notes") {
        const char* json_str = R"({
            "tag_name": "v1.0.0",
            "body": "Fixed emoji display \ud83d\ude80 and Chinese chars \u4e2d\u6587"
        })";

        REQUIRE(helix::parse_github_release(json_str, release, error));
        REQUIRE_FALSE(release.release_notes.empty());
    }

    SECTION("very long release notes") {
        std::string long_body(10000, 'x');
        std::string json_str = R"({"tag_name": "v1.0.0", "body": ")" + long_body + R"("})";

        REQUIRE(helix::parse_github_release(json_str, release, error));
        REQUIRE(release.release_notes.length() == 10000);
    }

    SECTION("an asset name carrying no platform key is not selected") {
        // A wrong-platform binary bricks the device it lands on, so a name the
        // platform rule does not recognise leaves the update unavailable
        // rather than guessing. The release still parses; download_url stays
        // empty. Both spellings below miss the rule for the same reason: no
        // "-<platform>-v<digit>" between the prefix and the extension.
        const std::string json_str = R"({
            "tag_name": "v1.0.0",
            "assets": [)" + asset_json("helixscreen-1.0.0.tar.gz") +
                                     "," + asset_json("helix screen_v1.0.0_(arm64).tar.gz") + R"(]
        })";

        REQUIRE(helix::parse_github_release(json_str, release, error));
        CHECK(release.version == "1.0.0");
        CHECK(release.download_url.empty());
    }
}

// ============================================================================
// Download Status Types and Subjects
// ============================================================================

TEST_CASE("UpdateChecker download status enum values", "[update_checker]") {
    REQUIRE(static_cast<int>(UpdateChecker::DownloadStatus::Idle) == 0);
    REQUIRE(static_cast<int>(UpdateChecker::DownloadStatus::Confirming) == 1);
    REQUIRE(static_cast<int>(UpdateChecker::DownloadStatus::Downloading) == 2);
    REQUIRE(static_cast<int>(UpdateChecker::DownloadStatus::Verifying) == 3);
    REQUIRE(static_cast<int>(UpdateChecker::DownloadStatus::Installing) == 4);
    REQUIRE(static_cast<int>(UpdateChecker::DownloadStatus::Complete) == 5);
    REQUIRE(static_cast<int>(UpdateChecker::DownloadStatus::Error) == 6);
    REQUIRE(static_cast<int>(UpdateChecker::DownloadStatus::Restarting) == 7);
}

TEST_CASE_METHOD(HelixTestFixture, "UpdateChecker report_download_status transitions to Restarting",
                 "[update_checker]") {
    auto& checker = UpdateChecker::instance();
    checker.init();

    checker.report_download_status(UpdateChecker::DownloadStatus::Restarting, 100,
                                   "v1.0.0 installed!");
    REQUIRE(checker.get_download_status() == UpdateChecker::DownloadStatus::Restarting);
    REQUIRE(checker.get_download_progress() == 100);

    // Reset back to idle for other tests
    checker.report_download_status(UpdateChecker::DownloadStatus::Idle, 0, "");
    checker.shutdown();
}

TEST_CASE("UpdateChecker download state initial values", "[update_checker]") {
    auto& checker = UpdateChecker::instance();
    checker.init();

    REQUIRE(checker.get_download_status() == UpdateChecker::DownloadStatus::Idle);
    REQUIRE(checker.get_download_progress() == 0);
    REQUIRE(checker.get_download_error().empty());

    checker.shutdown();
}

TEST_CASE("UpdateChecker download subjects exist after init", "[update_checker]") {
    auto& checker = UpdateChecker::instance();
    checker.init();

    REQUIRE(checker.download_status_subject() != nullptr);
    REQUIRE(checker.download_progress_subject() != nullptr);
    REQUIRE(checker.download_text_subject() != nullptr);

    REQUIRE(lv_subject_get_int(checker.download_status_subject()) == 0);
    REQUIRE(lv_subject_get_int(checker.download_progress_subject()) == 0);

    checker.shutdown();
}

TEST_CASE("UpdateChecker get_download_path returns valid path", "[update_checker]") {
    auto& checker = UpdateChecker::instance();
    checker.init();

    auto path = checker.get_download_path();
    REQUIRE(!path.empty());
    REQUIRE(path.find("helixscreen-update.tar.gz") != std::string::npos);

    checker.shutdown();
}

TEST_CASE("UpdateChecker stages downloads under dot-prefixed names", "[update_checker]") {
    // Boards whose gcodes root IS the data partition list every plainly named
    // file in the print picker, so the staged archive must hide behind a
    // leading dot in both archive formats. The property is the dot, not the
    // spelling of the name.
    SECTION("tar.gz release") {
        const std::string name =
            UpdateChecker::download_filename_for_url("https://r.example/helixscreen.tar.gz");
        INFO(name);
        REQUIRE(!name.empty());
        REQUIRE(name.front() == '.');
        REQUIRE(name.compare(name.size() - 7, 7, ".tar.gz") == 0);
    }
    SECTION("zip release") {
        const std::string name =
            UpdateChecker::download_filename_for_url("https://r.example/helixscreen.zip");
        INFO(name);
        REQUIRE(!name.empty());
        REQUIRE(name.front() == '.');
        REQUIRE(name.compare(name.size() - 4, 4, ".zip") == 0);
    }
}

// Helper: assert the staging dir is NOT within-or-equal-to install_root. This
// is the load-bearing safety invariant — TMP_DIR is rm -rf'd on cleanup AND the
// installer's --update flow (release.sh) does dotfile `rm -rf` inside INSTALL_DIR
// and `mv INSTALL_DIR ...` during the atomic swap. A staging dir under
// INSTALL_DIR would be deleted/relocated out from under the extract → wiped
// install falsely reported as success, or a rollback.
static void require_outside_install_root(const std::string& staging,
                                         const std::string& install_root) {
    REQUIRE(staging != install_root);
    REQUIRE(staging.rfind(install_root + "/", 0) != 0);
}

TEST_CASE("UpdateChecker install_failure_detail names the cause, not the step",
          "[update_checker][install_failure_detail]") {
    using UC = UpdateChecker;

    // The installer's step line ("[n/N] <title> ... FAILED") follows the
    // [ERROR] lines that say why; the touchscreen needs the why.
    SECTION("an [ERROR] line wins over a later FAILED step line") {
        const std::vector<std::string> lines = {
            "[3/6] Downloaded ... ok (40 MB)",
            "      \033[0;31m[ERROR]\033[0m Not enough space on /opt (12MB free)",
            "[4/6] Installed files ... FAILED",
            "Nothing on your printer was changed after this step.",
        };
        REQUIRE(UC::install_failure_detail(lines) ==
                "[ERROR] Not enough space on /opt (12MB free)");
    }

    SECTION("the first substantive [ERROR] line is the one shown") {
        const std::vector<std::string> lines = {
            "[ERROR] first",
            "[ERROR] second",
            "[2/6] Downloaded ... FAILED",
        };
        REQUIRE(UC::install_failure_detail(lines) == "[ERROR] first");
    }

    SECTION("a refusal block names its cause first; the how-to-fix tail is not it") {
        // check_service_dest_space prints an [ERROR] block: the failing
        // operation, then the filesystem, then what the user should do. The
        // closing advice line points at context the touchscreen never shows.
        const std::vector<std::string> lines = {
            "[ERROR] Cannot write the service definition to /etc/init.d.",
            "[ERROR] Filesystem: overlayfs:/overlay (0MB free) -- full or read-only.",
            "[ERROR] ",
            "[ERROR] Deleting print files or gcode will NOT help.",
            "[ERROR] Free a few MB there, then re-run this installer.",
        };
        REQUIRE(UC::install_failure_detail(lines) ==
                "[ERROR] Cannot write the service definition to /etc/init.d.");
    }

    SECTION("a content-free [ERROR] separator is never the cause") {
        const std::vector<std::string> lines = {
            "[ERROR] ",
            "[ERROR] real cause",
        };
        REQUIRE(UC::install_failure_detail(lines) == "[ERROR] real cause");
    }

    SECTION("without an [ERROR] line, the last ERROR or FAILED line") {
        const std::vector<std::string> lines = {
            "[WARN] careful",
            "[2/6] Downloaded ... FAILED (interrupted)",
        };
        REQUIRE(UC::install_failure_detail(lines) == "[2/6] Downloaded ... FAILED (interrupted)");
    }

    SECTION("an error before a completed step is not the cause") {
        const std::vector<std::string> lines = {
            "      [ERROR] Could not seed settings",
            "[5/6] Connected to Moonraker ... ok (update manager)",
            "      systemctl enable helixscreen failed (exit 1):",
            "        Failed to enable unit: Unit file helixscreen.service is masked.",
            "[6/6] Starting HelixScreen ... FAILED",
        };
        REQUIRE(UC::install_failure_detail(lines) ==
                "systemctl enable helixscreen failed (exit 1):");
    }

    SECTION("a completed step clears earlier errors and warnings") {
        const std::vector<std::string> lines = {
            "[ERROR] stale",
            "WARNING: stale",
            "[4/6] Set up service ... ok",
            "[5/6] Connecting to Moonraker ... FAILED (interrupted)",
        };
        REQUIRE(UC::install_failure_detail(lines) ==
                "[5/6] Connecting to Moonraker ... FAILED (interrupted)");
    }

    SECTION("a failed command outranks a later FAILED step line") {
        const std::vector<std::string> lines = {
            "      apt-get install -y unzip failed (exit 100):",
            "        E: Unable to locate package unzip",
            "[2/7] Installing libraries ... FAILED",
        };
        REQUIRE(UC::install_failure_detail(lines) == "apt-get install -y unzip failed (exit 100):");
    }

    SECTION("a WARNING line only when nothing failed louder") {
        const std::vector<std::string> lines = {"ok", "WARNING: low disk"};
        REQUIRE(UC::install_failure_detail(lines) == "WARNING: low disk");
    }

    SECTION("nothing to show") {
        REQUIRE(UC::install_failure_detail({"all fine"}).empty());
    }
}

TEST_CASE("UpdateChecker install_failure_telemetry_detail scrubs the cause line",
          "[update_checker][install_failure_detail][1813]") {
    using UC = UpdateChecker;
    const std::vector<std::string> lines = {
        "[3/6] Downloaded ... ok (40 MB)",
        "      \033[0;31m[ERROR]\033[0m Cannot write /home/alice/printer_data/x on k1max at "
        "192.168.1.50 via mirror.example.net",
        "[4/6] Installed files ... FAILED",
    };
    const std::string out = UC::install_failure_telemetry_detail(lines, {"k1max"});
    INFO(out);
    CHECK(out == "[ERROR] Cannot write <path> on <id> at <ip> via <host>");

    const std::vector<std::string> long_line = {"[ERROR] " + std::string(300, 'x')};
    CHECK(UC::install_failure_telemetry_detail(long_line, {}).size() == 120);
    CHECK(UC::install_failure_telemetry_detail({"all fine"}, {}).empty());
}

TEST_CASE("UpdateChecker telemetry_release_host keeps only release hosts",
          "[update_checker][1813]") {
    using UC = UpdateChecker;
    CHECK(UC::telemetry_release_host("releases.helixscreen.org") == "releases.helixscreen.org");
    CHECK(UC::telemetry_release_host("Release-Assets.GitHubUserContent.com") ==
          "release-assets.githubusercontent.com");
    CHECK(UC::telemetry_release_host("objects.githubusercontent.com") ==
          "objects.githubusercontent.com");
    CHECK(UC::telemetry_release_host("mainsail.local") == "other");
    CHECK(UC::telemetry_release_host("192.168.1.50") == "other");
    CHECK(UC::telemetry_release_host("evil.releases.helixscreen.org.example") == "other");
    CHECK(UC::telemetry_release_host("").empty());
}

TEST_CASE("UpdateChecker probes the service destination only where an update writes it",
          "[update_checker][1778]") {
    using UC = UpdateChecker;
    // A SysV root install refreshes its init script during the update, so a
    // full or read-only /etc/init.d must stop it before the download.
    CHECK(UC::update_writes_service_dest(true, false));
    // Under systemd the app runs in its unit's ProtectSystem=strict sandbox,
    // where /etc is read-only even for root, and a self-update writes no unit:
    // the next start's root ExecStartPre refreshes it.
    CHECK_FALSE(UC::update_writes_service_dest(true, true));
    // A non-root app never installs directly.
    CHECK_FALSE(UC::update_writes_service_dest(false, false));
    CHECK_FALSE(UC::update_writes_service_dest(false, true));
}

TEST_CASE("UpdateChecker knows whether a service definition is already installed",
          "[update_checker][1778]") {
    using UC = UpdateChecker;
    namespace fs = std::filesystem;
    const fs::path base =
        fs::temp_directory_path() / ("helix-svc-installed-" + std::to_string(getpid()));
    fs::remove_all(base);
    fs::create_directories(base);
    auto touch = [&](const char* name) { std::ofstream(base / name) << "x"; };

    // A self-update leaves an installed init script alone, so an unwritable
    // init dir only blocks the update when there is no script to keep.
    SECTION("an init script carrying the service name counts") {
        touch("S50other");
        touch("S99helixscreen");
        CHECK(UC::service_definition_installed(base.string()));
    }
    SECTION("the K2 procd shim name counts") {
        touch("helixscreen");
        CHECK(UC::service_definition_installed(base.string()));
    }
    SECTION("other services alone do not") {
        touch("S50other");
        CHECK_FALSE(UC::service_definition_installed(base.string()));
    }
    SECTION("a leftover space probe is not a service definition") {
        touch(".helixscreen-space-probe.1234");
        CHECK_FALSE(UC::service_definition_installed(base.string()));
    }
    SECTION("a missing or empty dir has none") {
        CHECK_FALSE(UC::service_definition_installed(base.string()));
        CHECK_FALSE(UC::service_definition_installed((base / "absent").string()));
        CHECK_FALSE(UC::service_definition_installed(""));
    }

    fs::remove_all(base);
}

TEST_CASE("UpdateChecker service_dest_probe_error mirrors the installer's write probe",
          "[update_checker][1778]") {
    using UC = UpdateChecker;
    namespace fs = std::filesystem;
    const fs::path base = fs::temp_directory_path() / ("helix-probe-" + std::to_string(getpid()));
    fs::remove_all(base);
    fs::create_directories(base);

    // The operation under test is a NEW-file write: overwriting an existing
    // file needs no fresh blocks and succeeds on a full filesystem, which is
    // why the probe must create its own file and leave nothing behind.
    SECTION("a writable init dir probes clean and leaves no litter") {
        REQUIRE(UC::service_dest_probe_error(base.string()).empty());
        std::error_code ec;
        CHECK(fs::is_empty(base, ec));
    }

    SECTION("a missing init dir is a failure, not a pass") {
        const std::string msg = UC::service_dest_probe_error((base / "absent").string());
        REQUIRE_FALSE(msg.empty());
        CHECK(msg.find("absent") != std::string::npos);
    }

    SECTION("a path under a non-directory fails for any uid") {
        const fs::path blocker = base / "blocker";
        {
            std::ofstream out(blocker);
            out << "x";
        }
        REQUIRE_FALSE(UC::service_dest_probe_error((blocker / "init.d").string()).empty());
    }

    fs::remove_all(base);
}

TEST_CASE("UpdateChecker compute_update_staging_dir derives a safe subdir", "[update_checker]") {
    using UC = UpdateChecker;

    // COLLISION: download dir == install root (the common self-update case,
    // e.g. both /home/pi/helixscreen). Staging MUST relocate to a SIBLING of
    // the install dir, never a subdir of it.
    {
        const std::string tarball = "/home/pi/helixscreen/helixscreen-update.tar.gz";
        const std::string install_root = "/home/pi/helixscreen";
        auto staging = UC::compute_update_staging_dir(tarball, install_root);
        REQUIRE(staging == "/home/pi/.helix-update-staging");
        require_outside_install_root(staging, install_root);
        REQUIRE(staging.find("/.helix-update-staging") != std::string::npos);
    }

    // COLLISION with a deeper download dir INSIDE the install root: still
    // relocate to the install root's parent (sibling of the install dir).
    {
        const std::string tarball = "/home/pi/helixscreen/dl/helixscreen-update.tar.gz";
        const std::string install_root = "/home/pi/helixscreen";
        auto staging = UC::compute_update_staging_dir(tarball, install_root);
        REQUIRE(staging == "/home/pi/.helix-update-staging");
        require_outside_install_root(staging, install_root);
    }

    // NON-COLLISION: download dir on a different partition than the install
    // root. Leave the base at the download dir — it's already outside.
    {
        const std::string tarball = "/data/helixscreen-update.tar.gz";
        const std::string install_root = "/home/pi/helixscreen";
        auto staging = UC::compute_update_staging_dir(tarball, install_root);
        REQUIRE(staging == "/data/.helix-update-staging");
        require_outside_install_root(staging, install_root);
    }

    // ANCESTOR: download dir is the PARENT of the install root. Already a
    // sibling location of the install dir — must NOT be relocated.
    {
        const std::string tarball = "/home/pi/helixscreen-update.tar.gz";
        const std::string install_root = "/home/pi/helixscreen";
        auto staging = UC::compute_update_staging_dir(tarball, install_root);
        REQUIRE(staging == "/home/pi/.helix-update-staging");
        require_outside_install_root(staging, install_root);
    }

    // Empty install_root (unknown): fall back to plain dirname behaviour.
    {
        const std::string tarball = "/data/helixscreen/helixscreen-update.tar.gz";
        auto staging = UC::compute_update_staging_dir(tarball, "");
        REQUIRE(staging == "/data/helixscreen/.helix-update-staging");
        REQUIRE(staging.find("//") == std::string::npos);
    }

    // Trailing slashes on install_root must not defeat the within-or-equal
    // comparison — still a collision, still relocated.
    {
        const std::string tarball = "/home/pi/helixscreen/helixscreen-update.tar.gz";
        auto staging = UC::compute_update_staging_dir(tarball, "/home/pi/helixscreen/");
        REQUIRE(staging == "/home/pi/.helix-update-staging");
    }

    // Tarball sitting at filesystem root, unknown install root: the directory
    // is "/". Result is "/.helix-update-staging" and must NOT equal "/".
    {
        const std::string tarball = "/helixscreen-update.tar.gz";
        auto staging = UC::compute_update_staging_dir(tarball, "");
        REQUIRE(staging == "/.helix-update-staging");
        REQUIRE(staging != "/");
    }

    // Bare filename (no directory component) resolves against "." rather than
    // producing a bare "/.helix-update-staging" at the root.
    {
        const std::string tarball = "helixscreen-update.tar.gz";
        auto staging = UC::compute_update_staging_dir(tarball, "");
        REQUIRE(staging == "./.helix-update-staging");
        REQUIRE(staging != ".");
    }
}

TEST_CASE("UpdateChecker required_download_space_bytes asks for what the installer needs",
          "[update_checker]") {
    using UC = UpdateChecker;
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;

    // install.sh's extract_release refuses unless TMP_DIR's filesystem holds
    // three times the archive plus 20 MB, measured with the archive already on
    // disk beside it. The installer rounds the archive up to whole megabytes
    // and the free space down, and the installer script is extracted beside the
    // archive first: 70 + 3 x 70 + 20 + 8, and 500 + 3 x 500 + 20 + 8.
    REQUIRE(UC::required_download_space_bytes(70 * kMiB) == 308 * kMiB);
    REQUIRE(UC::required_download_space_bytes(500 * kMiB) == 2028 * kMiB);

    // A small archive stays at the safety floor.
    REQUIRE(UC::required_download_space_bytes(1024) == 50 * kMiB);

    // Unknown size: the same rule for the largest archive a release ships, 80 MB.
    REQUIRE(UC::required_download_space_bytes(0) == 348 * kMiB);
}

TEST_CASE("UpdateChecker suppression reason names the cause that fired", "[update_checker]") {
    using UC = UpdateChecker;
    CHECK(
        std::string(UC::suppression_reason(true, true)).find("HELIX_DISABLE_AUTO_UPDATES is set") !=
        std::string::npos);
    // A platform whose default is firmware-managed, with the flag unset: the
    // report must not send support looking for a flag nobody set.
    const std::string platform_default = UC::suppression_reason(false, true);
    CHECK(platform_default.find("HELIX_DISABLE_AUTO_UPDATES is set") == std::string::npos);
    CHECK(platform_default.find("platform") != std::string::npos);
    CHECK(std::string(UC::suppression_reason(false, false)) ==
          "install tree not writable and root not obtainable");
}

TEST_CASE("statvfs result wider than 32-bit doesn't truncate", "[update_checker]") {
    // Regression: bundle D6LPLAYP reported "178.3 MB free" across a 60 GiB
    // rootfs with 46 GB actually free, because get_available_space() computed
    // f_bavail * f_frsize in size_t (32-bit on pi32/armhf/MIPS32) and the
    // product wrapped mod 2^32. The threshold check then over-blocked an
    // update on a device with tons of disk space.
    //
    // This test locks in the multiplication semantics. The values below are
    // taken from the bundle: 11,580,559 free 4 KiB blocks on a 60 GiB ext4.
    constexpr unsigned long blocks = 11'580'559UL;
    constexpr unsigned long frsize = 4096UL;

    // Correct: widen BEFORE multiplying. ~46 GB.
    const uint64_t bytes = static_cast<uint64_t>(blocks) * static_cast<uint64_t>(frsize);
    REQUIRE(bytes == 47'433'969'664ULL);
    REQUIRE(bytes / (1024ULL * 1024ULL) > 45'000ULL); // > 45 GiB

    // What the bug looked like: 32-bit truncated product reproduces the
    // ~181 MiB the user saw in the bundle. This branch is documentary —
    // if anyone ever reintroduces a narrow cast, the helper above is the
    // contract that must hold.
    const uint32_t truncated =
        static_cast<uint32_t>(static_cast<uint32_t>(blocks) * static_cast<uint32_t>(frsize));
    REQUIRE(truncated < 200U * 1024U * 1024U);
}

TEST_CASE("UpdateChecker get_platform_asset_name format", "[update_checker]") {
    auto& checker = UpdateChecker::instance();
    checker.init();

    auto name = checker.get_platform_asset_name();
    REQUIRE(name.find("helixscreen-") != std::string::npos);
    REQUIRE(name.find(".zip") != std::string::npos);

    checker.shutdown();
}

TEST_CASE_METHOD(HelixTestFixture, "UpdateChecker download requires a signed, cached update",
                 "[update_checker]") {
    auto& checker = UpdateChecker::instance();
    checker.init();
    checker.clear_cache();

    // Should not crash or start download without cached update
    checker.start_download();
    REQUIRE(checker.get_download_status() == UpdateChecker::DownloadStatus::Error);

    // A release the GitHub fallback found can announce an update, never install one.
    checker.report_download_status(UpdateChecker::DownloadStatus::Idle, 0, "");
    UpdateCheckerTestAccess::seed_available_update(checker, "9.9.9", "", false);
    checker.start_download();
    CHECK(checker.get_download_status() == UpdateChecker::DownloadStatus::Error);
    CHECK(checker.get_download_error() == "The release list's signature could not be verified");
    CHECK_FALSE(checker.download_in_flight());

    checker.clear_cache();
    checker.shutdown();
}

// Drive the published print_lifecycle subject the way production does. The
// lifecycle is published by PrinterPrintState::publish_lifecycle_state(), which
// runs only from update_from_status() and set_print_start_state() — writing
// print_state_enum directly leaves it stale.
static void drive_lifecycle(PrinterState& ps, const char* wire_state, PrintStartPhase phase) {
    ps.print_state()
        .reset_print_start_state(); // force phase to IDLE so the next raise is a new print
    ps.update_from_status(json{{"print_stats", {{"state", wire_state}}}});
    ps.print_state().set_print_start_state(phase, "", 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

namespace {

/// These two drive the PROCESS-WIDE PrinterState, which HelixTestFixture does not
/// reset. A REQUIRE that fires before a trailing restore would throw and leave
/// print_lifecycle stuck at Preparing for every later test in the shard, which
/// then fails for a reason unrelated to its own subject. The destructor runs on
/// the throw path too.
struct GlobalPrintStateFixture : public HelixTestFixture {
    ~GlobalPrintStateFixture() override {
        auto& ps = get_printer_state();
        ps.print_state().reset_print_start_state();
        ps.update_from_status(nlohmann::json{{"print_stats", {{"state", "standby"}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

} // namespace

TEST_CASE_METHOD(GlobalPrintStateFixture,
                 "UpdateChecker refuses to download while a job owns the machine",
                 "[update_checker][job-holds-machine]") {
    // update_install_suppressed() returns BEFORE the print guard and touches no
    // download state, so on a firmware-managed or read-only install tree the
    // guard is unreachable and everything below would pass vacuously. Assert the
    // precondition rather than assume it.
    REQUIRE_FALSE(update_install_suppressed());

    auto& state = get_printer_state();
    state.init_subjects(false); // no-op when an earlier test already did it
    auto& checker = UpdateChecker::instance();
    checker.init();
    // Deliberately NO cached update. The print guard runs first, so its refusal
    // is the one that must be reported; nothing here can reach the download
    // thread on either side of the guard.
    checker.clear_cache();

    // Host-side pre-print block: print_stats still reads standby while the
    // lifecycle is already Preparing.
    drive_lifecycle(state, "standby", PrintStartPhase::BED_MESH);
    REQUIRE(state.print_state().get_print_lifecycle() == PrintState::Preparing);

    checker.start_download();

    CHECK(checker.get_download_status() == UpdateChecker::DownloadStatus::Error);
    // The discriminator. Reverting the guard to `job_state == PRINTING ||
    // job_state == PAUSED` does not make start_download() succeed — it makes it
    // fall through to the no-cached-update branch, which also reports Error.
    // Only the message tells the two refusals apart.
    CHECK(checker.get_download_error() == "Stop the print before installing updates");

    checker.shutdown();
    drive_lifecycle(state, "standby", PrintStartPhase::IDLE);
}

TEST_CASE_METHOD(GlobalPrintStateFixture,
                 "UpdateChecker allows a download when no job owns the machine",
                 "[update_checker][job-holds-machine]") {
    // Negative control for the test above: with the printer idle the print guard
    // must not fire, so the refusal comes from the missing cache instead. Without
    // this, a guard that refused unconditionally would satisfy both.
    REQUIRE_FALSE(update_install_suppressed());

    auto& state = get_printer_state();
    state.init_subjects(false); // no-op when an earlier test already did it
    auto& checker = UpdateChecker::instance();
    checker.init();
    checker.clear_cache();

    drive_lifecycle(state, "standby", PrintStartPhase::IDLE);
    REQUIRE(state.print_state().get_print_lifecycle() == PrintState::Idle);

    checker.start_download();

    CHECK(checker.get_download_status() == UpdateChecker::DownloadStatus::Error);
    CHECK(checker.get_download_error() == "No update information cached");

    checker.shutdown();
}

TEST_CASE("UpdateChecker platform key defaults to pi in native build",
          "[update_checker][platform]") {
    auto& checker = UpdateChecker::instance();
    checker.init();

    auto name = checker.get_platform_asset_name();
    // In native builds (no HELIX_PLATFORM_* define), defaults to "pi"
    // Asset name format: helixscreen-{platform}.zip
    REQUIRE(name == "helixscreen-pi.zip");

    checker.shutdown();
}

// ============================================================================
// Dismissed Version Tests
// ============================================================================

TEST_CASE("UpdateChecker dismissed version logic", "[update_checker][dismissed]") {
    auto& checker = UpdateChecker::instance();
    checker.init();

    // Clear any previously dismissed version
    auto* config = Config::get_instance();
    config->set<std::string>("/update/dismissed_version", "");
    config->save();

    SECTION("is_version_dismissed returns false when no dismissed version in config") {
        REQUIRE_FALSE(checker.is_version_dismissed("1.2.0"));
    }

    SECTION("is_version_dismissed returns true when version matches dismissed") {
        config->set<std::string>("/update/dismissed_version", "1.2.0");
        config->save();

        REQUIRE(checker.is_version_dismissed("1.2.0"));
    }

    SECTION("is_version_dismissed returns false for newer version than dismissed") {
        config->set<std::string>("/update/dismissed_version", "1.2.0");
        config->save();

        REQUIRE_FALSE(checker.is_version_dismissed("1.3.0"));
    }

    SECTION("is_version_dismissed returns true for older version than dismissed") {
        config->set<std::string>("/update/dismissed_version", "1.2.0");
        config->save();

        REQUIRE(checker.is_version_dismissed("1.1.0"));
    }

    SECTION("dismiss_current_version persists to config") {
        // We need a cached update for dismiss_current_version to work
        // Since we can't easily set cached_info_ without a real check,
        // test via the config path directly
        // This tests the config interaction pattern
        auto dismissed = config->get<std::string>("/update/dismissed_version", "");
        // After clearing, should be empty
        REQUIRE(dismissed.empty());
    }

    checker.shutdown();
}

// ============================================================================
// Auto-Check Timer Tests
// ============================================================================

TEST_CASE("UpdateChecker auto-check timer lifecycle", "[update_checker][auto_check]") {
    auto& checker = UpdateChecker::instance();
    checker.init();

    SECTION("start_auto_check creates timer (returns without crash)") {
        REQUIRE_NOTHROW(checker.start_auto_check());
        // Clean up
        checker.stop_auto_check();
    }

    SECTION("stop_auto_check cleans up timer") {
        checker.start_auto_check();
        REQUIRE_NOTHROW(checker.stop_auto_check());
    }

    SECTION("double start_auto_check is safe (idempotent)") {
        REQUIRE_NOTHROW(checker.start_auto_check());
        REQUIRE_NOTHROW(checker.start_auto_check());
        checker.stop_auto_check();
    }

    SECTION("stop_auto_check before start_auto_check is safe") {
        REQUIRE_NOTHROW(checker.stop_auto_check());
    }

    SECTION("stop_auto_check after stop_auto_check is safe") {
        checker.start_auto_check();
        REQUIRE_NOTHROW(checker.stop_auto_check());
        REQUIRE_NOTHROW(checker.stop_auto_check());
    }

    checker.shutdown();
}

TEST_CASE("UpdateChecker notification subjects exist after init", "[update_checker][auto_check]") {
    auto& checker = UpdateChecker::instance();
    checker.init();

    SECTION("release_notes_subject returns non-null") {
        REQUIRE(checker.release_notes_subject() != nullptr);
    }

    SECTION("changelog_visible_subject returns non-null") {
        REQUIRE(checker.changelog_visible_subject() != nullptr);
    }

    SECTION("changelog_visible starts at 0") {
        REQUIRE(lv_subject_get_int(checker.changelog_visible_subject()) == 0);
    }

    SECTION("release_notes starts empty") {
        const char* notes = lv_subject_get_string(checker.release_notes_subject());
        REQUIRE(notes != nullptr);
        REQUIRE(std::string(notes).empty());
    }

    checker.shutdown();
}

// ============================================================================
// Installer Resolution Tests (tarball extraction preference)
// ============================================================================

namespace {

// Helper to create a temp directory
std::string make_temp_dir(const std::string& prefix) {
    std::string tmpl = "/tmp/" + prefix + "_XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char* result = mkdtemp(buf.data());
    return result ? std::string(result) : "";
}

// Helper to create a file with content and optional +x permission
void create_file(const std::string& path, const std::string& content, bool executable = false) {
    std::ofstream f(path);
    f << content;
    f.close();
    if (executable) {
        chmod(path.c_str(), 0755);
    }
}

// Helper to recursively remove a directory
void remove_dir(const std::string& path) {
    std::string cmd = "rm -rf " + path;
    std::system(cmd.c_str());
}

} // anonymous namespace

TEST_CASE("find_local_installer with custom search paths", "[update_checker][installer]") {
    auto tmp = make_temp_dir("helix_test_installer");
    REQUIRE(!tmp.empty());

    SECTION("finds installer in extra search path") {
        std::string installer_path = tmp + "/install.sh";
        create_file(installer_path, "#!/bin/sh\necho test\n", true);

        auto found = UpdateChecker::find_local_installer({installer_path});
        REQUIRE(found == installer_path);
    }

    SECTION("extra search paths take priority over well-known paths") {
        std::string installer_path = tmp + "/install.sh";
        create_file(installer_path, "#!/bin/sh\necho custom\n", true);

        auto found = UpdateChecker::find_local_installer({installer_path});
        // Should find our custom path, not a well-known one
        REQUIRE(found == installer_path);
    }

    SECTION("returns empty when no installer exists") {
        // Search only in our empty temp dir — nothing executable there
        std::string nonexistent = tmp + "/nonexistent/install.sh";
        auto found = UpdateChecker::find_local_installer({nonexistent});
        // The key test: nonexistent path is NOT returned
        REQUIRE(found != nonexistent);
    }

    SECTION("skips non-executable files") {
        std::string installer_path = tmp + "/install.sh";
        create_file(installer_path, "#!/bin/sh\necho test\n", false); // NOT executable

        auto found = UpdateChecker::find_local_installer({installer_path});
        // Should not find the non-executable file
        REQUIRE(found != installer_path);
    }

    SECTION("finds first executable in multiple extra paths") {
        std::string first = tmp + "/first_install.sh";
        std::string second = tmp + "/second_install.sh";
        create_file(first, "#!/bin/sh\necho first\n", true);
        create_file(second, "#!/bin/sh\necho second\n", true);

        auto found = UpdateChecker::find_local_installer({first, second});
        REQUIRE(found == first);
    }

    SECTION("skips missing first path, finds second") {
        std::string missing = tmp + "/missing_install.sh";
        std::string present = tmp + "/present_install.sh";
        create_file(present, "#!/bin/sh\necho here\n", true);

        auto found = UpdateChecker::find_local_installer({missing, present});
        REQUIRE(found == present);
    }

    remove_dir(tmp);
}

TEST_CASE("Tarball installer extraction creates correct structure", "[update_checker][installer]") {
    // Test that a tarball containing helixscreen/install.sh can be extracted
    // and the extracted installer is usable
    auto tmp = make_temp_dir("helix_test_tarball");
    REQUIRE(!tmp.empty());

    SECTION("tarball with install.sh can be extracted") {
        // Create the directory structure: helixscreen/install.sh
        std::string inner_dir = tmp + "/helixscreen";
        mkdir(inner_dir.c_str(), 0755);
        create_file(inner_dir + "/install.sh", "#!/bin/sh\nexit 0\n", true);

        // Create tarball
        std::string tarball_path = tmp + "/test.tar.gz";
        std::string cmd = "tar czf " + tarball_path + " -C " + tmp + " helixscreen/install.sh";
        REQUIRE(std::system(cmd.c_str()) == 0);

        // Extract to a new location (simulating what do_install does)
        std::string extract_dir = tmp + "/extracted";
        mkdir(extract_dir.c_str(), 0750);

        std::string extract_cmd =
            "tar xzf " + tarball_path + " -C " + extract_dir + " helixscreen/install.sh";
        REQUIRE(std::system(extract_cmd.c_str()) == 0);

        // Verify the extracted installer exists and is readable
        std::string extracted_installer = extract_dir + "/helixscreen/install.sh";
        REQUIRE(access(extracted_installer.c_str(), R_OK) == 0);

        // Make it executable (as do_install does)
        chmod(extracted_installer.c_str(), 0755);
        REQUIRE(access(extracted_installer.c_str(), X_OK) == 0);

        // Verify content matches
        std::ifstream f(extracted_installer);
        std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        REQUIRE(content.find("#!/bin/sh") != std::string::npos);
        REQUIRE(content.find("exit 0") != std::string::npos);
    }

    SECTION("tarball without install.sh triggers fallback") {
        // Create a tarball with only the binary, no install.sh
        std::string inner_dir = tmp + "/helixscreen/bin";
        std::string mkdir_cmd = "mkdir -p " + inner_dir;
        std::system(mkdir_cmd.c_str());
        create_file(inner_dir + "/helix-screen", "fake-binary", false);

        std::string tarball_path = tmp + "/no-installer.tar.gz";
        std::string cmd =
            "tar czf " + tarball_path + " -C " + tmp + " helixscreen/bin/helix-screen";
        REQUIRE(std::system(cmd.c_str()) == 0);

        // Try to extract install.sh — should fail
        std::string extract_dir = tmp + "/extracted2";
        mkdir(extract_dir.c_str(), 0750);

        std::string extract_cmd = "tar xzf " + tarball_path + " -C " + extract_dir +
                                  " helixscreen/install.sh 2>/dev/null";
        int ret = std::system(extract_cmd.c_str());
        // tar returns non-zero when the specified member doesn't exist
        REQUIRE(ret != 0);

        // Extracted installer should not exist
        std::string extracted_installer = extract_dir + "/helixscreen/install.sh";
        REQUIRE(access(extracted_installer.c_str(), R_OK) != 0);
    }

    remove_dir(tmp);
}

// ============================================================================
// extract_installer_from_tarball tests
//
// These tests exercise the actual production code path that was silently broken
// by the gunzip -k incompatibility on older BusyBox. They call
// UpdateChecker::extract_installer_from_tarball() directly to verify the logic
// that do_install() depends on.
// ============================================================================

namespace {

// Resolve path to tests/fixtures/update/ using __FILE__.
// __FILE__ may be absolute or relative depending on build system.
std::string get_update_fixture_dir() {
    std::string src = __FILE__;

    // Handle both absolute (".../tests/unit/...") and relative ("tests/unit/...") paths
    auto pos = src.rfind("/tests/unit/");
    if (pos != std::string::npos) {
        return src.substr(0, pos) + "/tests/fixtures/update/";
    }

    // Relative path starting with "tests/unit/"
    if (src.find("tests/unit/") == 0) {
        return "tests/fixtures/update/";
    }

    return "";
}

} // namespace

TEST_CASE("do_install never runs the installer in test mode",
          "[update_checker][installer][do_install][test_mode]") {
    auto tmp = make_temp_dir("helix_install_testmode");
    REQUIRE(!tmp.empty());

    // An installer that only leaves a marker, so a missing gate shows up as the
    // marker existing rather than as anything done to the host.
    const std::string marker = tmp + "/installer_ran";
    std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh", "#!/bin/sh\ntouch '" + marker + "'\n", true);
    const std::string tarball = tmp + "/release.tar.gz";
    std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);

    // A child process makes the install: past the installer, do_install()
    // ends the process to restart it, which would take the assertions with it.
    const pid_t pid = fork();
    if (pid == 0) {
        ScopedRuntimeConfig scoped_config;
        get_runtime_config()->test_mode = true;
        auto& checker = UpdateChecker::instance();
        UpdateCheckerTestAccess::set_restart_action(checker, [] {});
        UpdateCheckerTestAccess::set_status_hold_ms(checker, 0, 0);
        UpdateCheckerTestAccess::do_install(checker, tarball);
        _exit(0);
    }
    REQUIRE(pid > 0);
    int wstatus = 0;
    for (int i = 0; i < 3000 && waitpid(pid, &wstatus, WNOHANG) == 0; ++i)
        usleep(10 * 1000);
    if (waitpid(pid, &wstatus, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &wstatus, 0);
        FAIL("do_install did not return within 30s");
    }

    CHECK(access(marker.c_str(), F_OK) != 0);
    CHECK(access(tarball.c_str(), F_OK) != 0);

    remove_dir(tmp);
}

TEST_CASE("A timed-out install.sh is stopped together with everything it started",
          "[update_checker][installer][do_install]") {
    auto tmp = make_temp_dir("helix_install_timeout");
    REQUIRE(!tmp.empty());
    // An installer stuck in a pipeline, with a child of its own still running.
    const std::string child_pid = tmp + "/child_pid";
    std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh",
                "#!/bin/sh\nsleep 300 &\necho $! > '" + child_pid + "'\nsleep 300\n", true);
    const std::string tarball = tmp + "/release.tar.gz";
    std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);

    const pid_t pid = fork();
    if (pid == 0) {
        ScopedRuntimeConfig scoped_config;
        get_runtime_config()->test_mode = false;
        helix::app_constants::update::detail::backup_fallback_dir_ref() = tmp + "/.helixscreen";
        auto& checker = UpdateChecker::instance();
        UpdateCheckerTestAccess::set_install_log(checker, tmp + "/install.log");
        UpdateCheckerTestAccess::set_install_timeout(checker, 2);
        UpdateCheckerTestAccess::set_restart_action(checker, [] {});
        UpdateCheckerTestAccess::set_status_hold_ms(checker, 0, 0);
        UpdateCheckerTestAccess::do_install(checker, tarball);
        _exit(0);
    }
    REQUIRE(pid > 0);
    int wstatus = 0;
    for (int i = 0; i < 3000 && waitpid(pid, &wstatus, WNOHANG) == 0; ++i)
        usleep(10 * 1000);
    if (waitpid(pid, &wstatus, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &wstatus, 0);
        FAIL("do_install did not return within 30s");
    }

    std::ifstream in(child_pid);
    pid_t child = 0;
    REQUIRE(in >> child);
    REQUIRE(child > 0);
    // Killed means gone, or a zombie: whichever ancestor reaps orphans here
    // takes the process asynchronously, so poll for it.
    const bool gone = wait_until_dead(child, std::chrono::seconds(2));
    if (!gone) {
        kill(child, SIGKILL);
    }
    CHECK(gone);

    remove_dir(tmp);
}

TEST_CASE("The installer is told the platform of the build that runs it",
          "[update_checker][installer][do_install]") {
    auto tmp = make_temp_dir("helix_install_platform");
    REQUIRE(!tmp.empty());
    const std::string seen = tmp + "/seen_platform";
    std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh",
                "#!/bin/sh\nprintf '%s' \"${HELIX_APP_PLATFORM-unset}\" > '" + seen + "'\nexit 1\n",
                true);
    const std::string tarball = tmp + "/release.tar.gz";
    std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);

    const pid_t pid = fork();
    if (pid == 0) {
        ScopedRuntimeConfig scoped_config;
        get_runtime_config()->test_mode = false;
        unsetenv("HELIX_APP_PLATFORM");
        helix::app_constants::update::detail::backup_fallback_dir_ref() = tmp + "/.helixscreen";
        auto& checker = UpdateChecker::instance();
        UpdateCheckerTestAccess::set_install_log(checker, tmp + "/install.log");
        UpdateCheckerTestAccess::set_restart_action(checker, [] {});
        UpdateCheckerTestAccess::set_status_hold_ms(checker, 0, 0);
        UpdateCheckerTestAccess::do_install(checker, tarball);
        _exit(0);
    }
    REQUIRE(pid > 0);
    int wstatus = 0;
    for (int i = 0; i < 3000 && waitpid(pid, &wstatus, WNOHANG) == 0; ++i)
        usleep(10 * 1000);
    if (waitpid(pid, &wstatus, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &wstatus, 0);
        FAIL("do_install did not return within 30s");
    }

    std::ifstream in(seen);
    std::string platform((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    REQUIRE_FALSE(helix::platform::current_key().empty());
    CHECK(platform == helix::platform::current_key());

    remove_dir(tmp);
}

TEST_CASE("The install log falls back beside the backups, outside the install tree",
          "[update_checker][installer][do_install]") {
    auto tmp = make_temp_dir("helix_install_log");
    REQUIRE(!tmp.empty());
    std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh", "#!/bin/sh\necho from-installer\nexit 1\n", true);
    const std::string tarball = tmp + "/release.tar.gz";
    std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);
    const std::string fallback = tmp + "/.helixscreen";

    const pid_t pid = fork();
    if (pid == 0) {
        ScopedRuntimeConfig scoped_config;
        get_runtime_config()->test_mode = false;
        helix::app_constants::update::detail::backup_fallback_dir_ref() = fallback;
        mkdir(fallback.c_str(), 0755);
        auto& checker = UpdateChecker::instance();
        // Unwritable even for root, so the fallback is always taken.
        UpdateCheckerTestAccess::set_install_log(checker, "/proc/helix-no-such-dir/install.log");
        UpdateCheckerTestAccess::set_restart_action(checker, [] {});
        UpdateCheckerTestAccess::set_status_hold_ms(checker, 0, 0);
        UpdateCheckerTestAccess::do_install(checker, tarball);
        _exit(0);
    }
    REQUIRE(pid > 0);
    int wstatus = 0;
    for (int i = 0; i < 3000 && waitpid(pid, &wstatus, WNOHANG) == 0; ++i)
        usleep(10 * 1000);
    if (waitpid(pid, &wstatus, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &wstatus, 0);
        FAIL("do_install did not return within 30s");
    }

    std::ifstream log(fallback + "/helixscreen-install.log");
    std::string line;
    std::getline(log, line);
    CHECK(line == "from-installer");
    CHECK(access((tarball + ".install.log").c_str(), F_OK) != 0);

    remove_dir(tmp);
}

TEST_CASE("do_install holds the self-restart sentinel while install.sh runs",
          "[update_checker][installer][do_install][sentinel]") {
    auto tmp = make_temp_dir("helix_install_sentinel");
    REQUIRE(!tmp.empty());
    const std::string fallback = tmp + "/.helixscreen";
    const std::string sentinel = fallback + "/self_restart_sentinel";

    // A failing installer that records what it saw: the sentinel exists, and
    // names it, while it runs.
    const std::string seen = tmp + "/seen";
    std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh",
                "#!/bin/sh\nsleep 1\n{ cat '" + sentinel +
                    "' 2>/dev/null || echo missing; "
                    "echo \"self=$$\"; } > '" +
                    seen + "'\nexit 1\n",
                true);
    const std::string tarball = tmp + "/release.tar.gz";
    std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);

    const pid_t pid = fork();
    if (pid == 0) {
        ScopedRuntimeConfig scoped_config;
        get_runtime_config()->test_mode = false;
        helix::app_constants::update::detail::backup_fallback_dir_ref() = fallback;
        auto& checker = UpdateChecker::instance();
        UpdateCheckerTestAccess::set_install_log(checker, tmp + "/install.log");
        UpdateCheckerTestAccess::set_restart_action(checker, [] {});
        UpdateCheckerTestAccess::set_status_hold_ms(checker, 0, 0);
        UpdateCheckerTestAccess::do_install(checker, tarball);
        _exit(0);
    }
    REQUIRE(pid > 0);
    int wstatus = 0;
    for (int i = 0; i < 3000 && waitpid(pid, &wstatus, WNOHANG) == 0; ++i)
        usleep(10 * 1000);
    if (waitpid(pid, &wstatus, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &wstatus, 0);
        FAIL("do_install did not return within 30s");
    }

    std::ifstream in(seen);
    std::string named, self;
    std::getline(in, named);
    std::getline(in, self);
    CHECK(self == "self=" + named);
    // The install failed, so no restart follows and the sentinel is gone.
    CHECK(access(sentinel.c_str(), F_OK) != 0);

    remove_dir(tmp);
}

TEST_CASE("A reconnect during the restart hold keeps the sentinel of a successful install",
          "[update_checker][installer][do_install][sentinel]") {
    auto tmp = make_temp_dir("helix_install_hold");
    REQUIRE(!tmp.empty());
    const std::string fallback = tmp + "/.helixscreen";
    const std::string sentinel = fallback + "/self_restart_sentinel";
    const std::string legacy = tmp + "/helixscreen_self_restart";
    std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh", "#!/bin/sh\nexit 0\n", true);
    const std::string tarball = tmp + "/release.tar.gz";
    std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);

    const pid_t pid = fork();
    if (pid == 0) {
        ScopedRuntimeConfig scoped_config;
        get_runtime_config()->test_mode = false;
        helix::app_constants::update::detail::backup_fallback_dir_ref() = fallback;
        helix::app_constants::update::detail::legacy_self_restart_sentinel_ref() = legacy;
        auto& checker = UpdateChecker::instance();
        UpdateCheckerTestAccess::set_install_log(checker, tmp + "/install.log");
        // The restart action stands in for the exit that follows the status hold:
        // a reconnect lands here, after the sentinel lost its pid and before exit.
        UpdateCheckerTestAccess::set_restart_action(checker, [&checker, &sentinel] {
            std::error_code ec;
            std::filesystem::last_write_time(
                sentinel, std::filesystem::file_time_type::clock::now() - std::chrono::seconds(60),
                ec);
            helix::test::FakeMoonrakerClient client;
            checker.settle_sentinel_after_connect(client);
        });
        UpdateCheckerTestAccess::set_status_hold_ms(checker, 0, 0);
        // This child runs no main loop, so the worker's own restart is the one that fires.
        UpdateCheckerTestAccess::set_restart_marshal_timeout_ms(checker, 0);
        UpdateCheckerTestAccess::do_install(checker, tarball);
        // The legacy sentinel lands at its configured path, never the host's /tmp.
        _exit(access(sentinel.c_str(), F_OK) != 0 ? 1 : access(legacy.c_str(), F_OK) != 0 ? 2 : 0);
    }
    REQUIRE(pid > 0);
    int wstatus = 0;
    for (int i = 0; i < 3000 && waitpid(pid, &wstatus, WNOHANG) == 0; ++i)
        usleep(10 * 1000);
    if (waitpid(pid, &wstatus, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &wstatus, 0);
        FAIL("do_install did not return within 30s");
    }
    INFO("child exit " << WEXITSTATUS(wstatus) << " (1: no sentinel, 2: no legacy sentinel)");
    CHECK((WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0));

    remove_dir(tmp);
}

TEST_CASE("A manual install ends an automatic update's rollback trial first",
          "[update_checker][installer][do_install][rollback]") {
    auto tmp = make_temp_dir("helix_install_disarm");
    REQUIRE(!tmp.empty());
    const std::string guard = tmp + "/rollback";
    mkdir(guard.c_str(), 0755);
    const std::string armed = guard + "/update_rollback.armed";
    create_file(armed, "install_dir=/x\n", false);

    // The installer records whether the trial was still armed when it ran.
    const std::string seen = tmp + "/seen";
    std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh",
                "#!/bin/sh\n{ [ -e '" + armed + "' ] && echo armed || echo disarmed; } > '" + seen +
                    "'\nexit 1\n",
                true);
    const std::string tarball = tmp + "/release.tar.gz";
    std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);

    const pid_t pid = fork();
    if (pid == 0) {
        ScopedRuntimeConfig scoped_config;
        get_runtime_config()->test_mode = false;
        setenv("HELIX_ROLLBACK_DIR", guard.c_str(), 1);
        helix::app_constants::update::detail::backup_fallback_dir_ref() = tmp + "/.helixscreen";
        auto& checker = UpdateChecker::instance();
        UpdateCheckerTestAccess::set_install_log(checker, tmp + "/install.log");
        UpdateCheckerTestAccess::set_restart_action(checker, [] {});
        UpdateCheckerTestAccess::set_status_hold_ms(checker, 0, 0);
        UpdateCheckerTestAccess::do_install(checker, tarball); // a manual (user) install
        _exit(0);
    }
    REQUIRE(pid > 0);
    int wstatus = 0;
    for (int i = 0; i < 3000 && waitpid(pid, &wstatus, WNOHANG) == 0; ++i)
        usleep(10 * 1000);
    if (waitpid(pid, &wstatus, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &wstatus, 0);
        FAIL("do_install did not return within 30s");
    }

    std::ifstream in(seen);
    std::string state;
    std::getline(in, state);
    CHECK(state == "disarmed");
    CHECK(access(armed.c_str(), F_OK) != 0);

    remove_dir(tmp);
}

TEST_CASE("An automatic install that fails after its swap arms the guard from the swap note",
          "[update_checker][installer][do_install][rollback]") {
    auto tmp = make_temp_dir("helix_install_swapped");
    REQUIRE(!tmp.empty());
    const std::string guard = tmp + "/rollback";
    mkdir(guard.c_str(), 0755);
    const std::string previous = tmp + "/helixscreen-app.old";

    // An installer that swapped the tree (and says so), then failed.
    std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh",
                "#!/bin/sh\nprintf 'previous_dir=%s\\n' '" + previous +
                    "' > \"$HELIX_UPDATE_SWAPPED_FILE\"\nexit 1\n",
                true);
    const std::string tarball = tmp + "/release.tar.gz";
    std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);

    const pid_t pid = fork();
    if (pid == 0) {
        ScopedRuntimeConfig scoped_config;
        get_runtime_config()->test_mode = false;
        setenv("HELIX_ROLLBACK_DIR", guard.c_str(), 1);
        helix::update::set_auto_rollback_supported_for_test(true);
        helix::app_constants::update::detail::backup_fallback_dir_ref() = tmp + "/.helixscreen";
        auto& checker = UpdateChecker::instance();
        UpdateCheckerTestAccess::set_install_log(checker, tmp + "/install.log");
        UpdateCheckerTestAccess::set_machine_busy_hook(checker, [] { return false; });
        UpdateCheckerTestAccess::set_stop_after_arm(checker, true);
        UpdateCheckerTestAccess::set_install_root(checker, tmp + "/helixscreen-app");
        UpdateCheckerTestAccess::set_restart_action(checker, [] {});
        UpdateCheckerTestAccess::set_status_hold_ms(checker, 0, 0);
        UpdateCheckerTestAccess::do_install_automatic(checker, tarball);
        _exit(0);
    }
    REQUIRE(pid > 0);
    int wstatus = 0;
    for (int i = 0; i < 3000 && waitpid(pid, &wstatus, WNOHANG) == 0; ++i)
        usleep(10 * 1000);
    if (waitpid(pid, &wstatus, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &wstatus, 0);
        FAIL("do_install did not return within 30s");
    }

    std::ifstream in(guard + "/update_rollback.armed");
    std::string marker((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(marker.find("install_dir=" + tmp + "/helixscreen-app\n") != std::string::npos);
    CHECK(marker.find("previous_dir=" + previous + "\n") != std::string::npos);
    CHECK(access((guard + "/update_rollback.swapped").c_str(), F_OK) != 0);

    remove_dir(tmp);
}

TEST_CASE("An automatic install that succeeds records its version for the scheduler",
          "[update_checker][installer][do_install][auto_update]") {
    auto tmp = make_temp_dir("helix_install_recorded");
    REQUIRE(!tmp.empty());
    std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh", "#!/bin/sh\nexit 0\n", true);
    const std::string tarball = tmp + "/release.tar.gz";
    std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);

    const pid_t pid = fork();
    if (pid == 0) {
        ScopedRuntimeConfig scoped_config;
        get_runtime_config()->test_mode = false;
        helix::app_constants::update::detail::backup_fallback_dir_ref() = tmp + "/.helixscreen";
        helix::app_constants::update::detail::legacy_self_restart_sentinel_ref() =
            tmp + "/helixscreen_self_restart";
        auto& checker = UpdateChecker::instance();
        UpdateCheckerTestAccess::seed_available_update(checker, "9.9.9");
        UpdateCheckerTestAccess::set_install_log(checker, tmp + "/install.log");
        UpdateCheckerTestAccess::set_machine_busy_hook(checker, [] { return false; });
        UpdateCheckerTestAccess::set_stop_after_arm(checker, true);
        UpdateCheckerTestAccess::set_install_root(checker, tmp + "/helixscreen-app");
        UpdateCheckerTestAccess::set_restart_action(checker, [] {});
        UpdateCheckerTestAccess::set_status_hold_ms(checker, 0, 0);
        UpdateCheckerTestAccess::do_install_automatic(checker, tarball);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        _exit(Config::get_instance()->get<std::string>("/update/auto_installed_version", "") ==
                      "9.9.9"
                  ? 0
                  : 1);
    }
    REQUIRE(pid > 0);
    int wstatus = 0;
    for (int i = 0; i < 3000 && waitpid(pid, &wstatus, WNOHANG) == 0; ++i)
        usleep(10 * 1000);
    if (waitpid(pid, &wstatus, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &wstatus, 0);
        FAIL("do_install did not return within 30s");
    }
    INFO("child exit " << WEXITSTATUS(wstatus) << " (1: the version was not recorded)");
    CHECK((WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0));

    remove_dir(tmp);
}

TEST_CASE("An automatic install that fails records nothing for the scheduler",
          "[update_checker][installer][do_install][auto_update]") {
    auto tmp = make_temp_dir("helix_install_unrecorded");
    REQUIRE(!tmp.empty());
    std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh", "#!/bin/sh\nexit 1\n", true);
    const std::string tarball = tmp + "/release.tar.gz";
    std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);

    const pid_t pid = fork();
    if (pid == 0) {
        ScopedRuntimeConfig scoped_config;
        get_runtime_config()->test_mode = false;
        helix::app_constants::update::detail::backup_fallback_dir_ref() = tmp + "/.helixscreen";
        helix::app_constants::update::detail::legacy_self_restart_sentinel_ref() =
            tmp + "/helixscreen_self_restart";
        auto& checker = UpdateChecker::instance();
        UpdateCheckerTestAccess::seed_available_update(checker, "9.9.9");
        UpdateCheckerTestAccess::set_install_log(checker, tmp + "/install.log");
        UpdateCheckerTestAccess::set_machine_busy_hook(checker, [] { return false; });
        UpdateCheckerTestAccess::set_stop_after_arm(checker, true);
        UpdateCheckerTestAccess::set_install_root(checker, tmp + "/helixscreen-app");
        UpdateCheckerTestAccess::set_restart_action(checker, [] {});
        UpdateCheckerTestAccess::set_status_hold_ms(checker, 0, 0);
        UpdateCheckerTestAccess::do_install_automatic(checker, tarball);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        _exit(Config::get_instance()->get<std::string>("/update/auto_installed_version", "").empty()
                  ? 0
                  : 1);
    }
    REQUIRE(pid > 0);
    int wstatus = 0;
    for (int i = 0; i < 3000 && waitpid(pid, &wstatus, WNOHANG) == 0; ++i)
        usleep(10 * 1000);
    if (waitpid(pid, &wstatus, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &wstatus, 0);
        FAIL("do_install did not return within 30s");
    }
    INFO("child exit " << WEXITSTATUS(wstatus) << " (1: a failed install was recorded)");
    CHECK((WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0));

    remove_dir(tmp);
}

TEST_CASE("extract_installer_from_tarball: tarball with install.sh",
          "[update_checker][installer][do_install]") {
    auto tmp = make_temp_dir("helix_extract_test");
    REQUIRE(!tmp.empty());

    SECTION("extracts installer from a well-formed release tarball") {
        // Build a minimal release tarball: helixscreen/install.sh
        std::string inner = tmp + "/helixscreen";
        mkdir(inner.c_str(), 0755);
        create_file(inner + "/install.sh", "#!/bin/sh\nexit 0\n", true);

        std::string tarball = tmp + "/release.tar.gz";
        std::string cmd =
            "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
        REQUIRE(std::system(cmd.c_str()) == 0);

        std::string extract_dir = tmp + "/extracted";
        mkdir(extract_dir.c_str(), 0750);

        auto result = UpdateChecker::extract_installer_from_tarball(tarball, extract_dir);

        REQUIRE(!result.empty());
        REQUIRE(result.find("install.sh") != std::string::npos);
        REQUIRE(access(result.c_str(), X_OK) == 0); // must be executable after extraction
    }

    SECTION("returns empty when install.sh is absent from tarball") {
        // Tarball with only the binary — no install.sh (replicates the CC1 packaging bug)
        std::string inner = tmp + "/helixscreen/bin";
        std::string mkdircmd = "mkdir -p " + inner;
        std::system(mkdircmd.c_str());
        create_file(inner + "/helix-screen", "fake-binary", false);

        std::string tarball = tmp + "/no-installer.tar.gz";
        std::string cmd = "cd " + tmp +
                          " && COPYFILE_DISABLE=1 tar czf no-installer.tar.gz"
                          " helixscreen/bin/helix-screen";
        REQUIRE(std::system(cmd.c_str()) == 0);

        std::string extract_dir = tmp + "/extracted2";
        mkdir(extract_dir.c_str(), 0750);

        auto result = UpdateChecker::extract_installer_from_tarball(tarball, extract_dir);
        REQUIRE(result.empty()); // no installer → empty, triggers find_local_installer fallback
    }

    SECTION("returns empty when tarball does not exist") {
        std::string extract_dir = tmp + "/extracted3";
        mkdir(extract_dir.c_str(), 0750);

        auto result =
            UpdateChecker::extract_installer_from_tarball(tmp + "/nonexistent.tar.gz", extract_dir);
        REQUIRE(result.empty());
    }

    SECTION("extracted installer is chmod +x regardless of permissions in archive") {
        std::string inner = tmp + "/helixscreen";
        mkdir(inner.c_str(), 0755);
        // Create install.sh without +x — extract_installer_from_tarball must chmod it
        create_file(inner + "/install.sh", "#!/bin/sh\nexit 0\n", false);

        std::string tarball = tmp + "/no-exec.tar.gz";
        std::string cmd =
            "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf no-exec.tar.gz helixscreen/install.sh";
        REQUIRE(std::system(cmd.c_str()) == 0);

        std::string extract_dir = tmp + "/extracted4";
        mkdir(extract_dir.c_str(), 0750);

        auto result = UpdateChecker::extract_installer_from_tarball(tarball, extract_dir);
        REQUIRE(!result.empty());
        REQUIRE(access(result.c_str(), X_OK) == 0); // function must have chmod +x'd it
    }

    remove_dir(tmp);
}

TEST_CASE("extract_installer_from_tarball: committed fixture tarballs",
          "[update_checker][installer][do_install]") {
    std::string fixture_dir = get_update_fixture_dir();
    REQUIRE(!fixture_dir.empty());

    SECTION("fixture WITH install.sh extracts successfully") {
        std::string tarball = fixture_dir + "helixscreen-pi-v99.0.0-test.tar.gz";
        if (access(tarball.c_str(), R_OK) != 0) {
            FAIL("Fixture file missing: " + tarball);
        }

        auto tmp = make_temp_dir("helix_fixture_ok");
        REQUIRE(!tmp.empty());

        auto result = UpdateChecker::extract_installer_from_tarball(tarball, tmp);
        REQUIRE(!result.empty());
        REQUIRE(access(result.c_str(), X_OK) == 0);

        remove_dir(tmp);
    }

    SECTION("fixture WITHOUT install.sh returns empty (replicates CC1 packaging bug)") {
        std::string tarball = fixture_dir + "helixscreen-pi-v99.0.0-no-installer.tar.gz";
        if (access(tarball.c_str(), R_OK) != 0) {
            FAIL("Fixture file missing: " + tarball);
        }

        auto tmp = make_temp_dir("helix_fixture_noinst");
        REQUIRE(!tmp.empty());

        // This is the exact failure mode CC1 users hit before the packaging fix:
        // tarball exists, install.sh is missing, do_install falls back to
        // find_local_installer() which returns "" on a fresh device → "Installer not found"
        auto result = UpdateChecker::extract_installer_from_tarball(tarball, tmp);
        REQUIRE(result.empty());

        remove_dir(tmp);
    }
}

TEST_CASE("extract_installer_from_tarball: works with empty PATH (systemd regression)",
          "[update_checker][installer][do_install][path]") {
    // Regression test for the Pi "Installer not found" bug:
    // systemd services run with a minimal PATH that may not include /usr/bin or /bin.
    // extract_installer_from_tarball must use absolute tool paths (via resolve_tool),
    // not bare names that depend on $PATH. If it uses bare names, execvp("tar", ...)
    // exits 127 → extraction fails → "Installer not found".

    std::string fixture_dir = get_update_fixture_dir();
    REQUIRE(!fixture_dir.empty());

    std::string tarball = fixture_dir + "helixscreen-pi-v99.0.0-test.tar.gz";
    if (access(tarball.c_str(), R_OK) != 0) {
        FAIL("Fixture file missing: " + tarball);
    }

    auto tmp = make_temp_dir("helix_path_test");
    REQUIRE(!tmp.empty());

    // Clear PATH to simulate a minimal systemd environment. The guard owns
    // both the set and the restore, and keeps the original value in storage
    // it owns (prestonbrown/helixscreen#1537). The tight scope restores PATH
    // before remove_dir(), whose rm needs the real PATH back.
    std::string result;
    {
        helix::ScopedEnv path_env("PATH", ""); // empty PATH — bare execvp("tar",...) would fail
        result = UpdateChecker::extract_installer_from_tarball(tarball, tmp);
    }

    remove_dir(tmp);

    // Must succeed: resolve_tool() finds tar/cp/gunzip via absolute paths
    REQUIRE(!result.empty());
}

// ============================================================================
// Platform Key & Architecture Validation
// ============================================================================

TEST_CASE("current_key returns a known platform", "[update_checker][platform]") {
    std::string platform = helix::platform::current_key();
    REQUIRE(!platform.empty());

    // Must be one of the supported platform keys. Keep in sync with the
    // release matrix in .github/workflows/release.yml and the #ifdef ladder in
    // helix::platform::current_key(). Adding a platform without an entry
    // here — AND a matching #elif in current_key — silently bricks
    // in-app updates for that platform (falls through to "pi", so the device
    // downloads the Pi tarball and ends up with missing shared libs).
    std::vector<std::string> known_platforms = {
        "pi",   "pi32", "x86",   "x86-desktop", "ad5m",  "k1",           "k2",
        "ad5x", "mips", "armv7", "cc1",         "esp32", "snapmaker-u1", "android"};
    bool found = false;
    for (const auto& p : known_platforms) {
        if (platform == p) {
            found = true;
            break;
        }
    }
    REQUIRE(found);
}

TEST_CASE("current_key matches compiled binary architecture", "[update_checker][platform][arch]") {
#ifndef __linux__
    SKIP("Linux-only: requires /proc/self/exe and ELF binary format");
#else
    // The platform key must agree with what we actually compiled as.
    // This catches the bug where uname() returned "aarch64" on a pi32 build.
    std::string platform = helix::platform::current_key();

    // Check that our own binary's ELF class matches the platform expectation
    FILE* f = fopen("/proc/self/exe", "rb");
    REQUIRE(f != nullptr);

    unsigned char elf_header[20];
    size_t n = fread(elf_header, 1, 20, f);
    fclose(f);
    REQUIRE(n == 20);

    // Verify ELF magic
    REQUIRE(elf_header[0] == 0x7F);
    REQUIRE(elf_header[1] == 'E');
    REQUIRE(elf_header[2] == 'L');
    REQUIRE(elf_header[3] == 'F');

    uint8_t elf_class = elf_header[4]; // 1 = 32-bit, 2 = 64-bit

    // Native dev builds report "pi" whatever the host, so only the class is
    // comparable here, not the machine.
    const auto* expected = helix::platform::find(platform);
    REQUIRE(expected != nullptr);
    REQUIRE(elf_class == expected->elf_class);
#endif
}

TEST_CASE("display_name returns non-empty string for all known platforms",
          "[update_checker][platform]") {
    // Mirror the known_platforms list from "current_key returns a known platform".
    // Every key that helix::platform::current_key() can return MUST have a display name.
    std::vector<std::string> known_platforms = {
        "pi",   "pi32", "x86",   "x86-desktop", "ad5m",  "k1",           "k2",
        "ad5x", "mips", "armv7", "cc1",         "esp32", "snapmaker-u1", "android"};

    for (const auto& key : known_platforms) {
        INFO("platform key: " << key);
        std::string name = helix::platform::display_name(key);
        REQUIRE(!name.empty());
        // Self-update ELF validation and debug-bundle file capture read the
        // same row, so a key without one silently loses both.
        REQUIRE(helix::platform::find(key) != nullptr);
    }
}

TEST_CASE("platform table gives every Linux platform an ELF expectation",
          "[update_checker][platform]") {
    // esp32 ships a firmware image, not an ELF release zip.
    for (const char* key : {"pi", "pi32", "x86", "x86-desktop", "ad5m", "k1", "k2", "ad5x", "mips",
                            "cc1", "snapmaker-u1"}) {
        INFO("platform key: " << key);
        const auto* p = helix::platform::find(key);
        REQUIRE(p != nullptr);
        REQUIRE(p->elf_class != 0);
    }
}

TEST_CASE("platform table marks which platforms name printer hardware",
          "[update_checker][platform]") {
    // Debug bundles compare this platform's display name against the user's
    // printer pick; generic hosts have no hardware name to compare.
    for (const char* key : {"pi", "pi32", "x86", "x86-desktop", "esp32"}) {
        INFO("platform key: " << key);
        REQUIRE_FALSE(helix::platform::find(key)->has_printer_hardware);
    }
    for (const char* key : {"ad5m", "ad5x", "mips", "k1", "k2", "cc1", "snapmaker-u1"}) {
        INFO("platform key: " << key);
        REQUIRE(helix::platform::find(key)->has_printer_hardware);
    }
}

TEST_CASE("mips platform validates MIPS32 LE and captures both boards' files",
          "[update_checker][platform]") {
    const auto* p = helix::platform::find("mips");
    REQUIRE(p != nullptr);
    REQUIRE(p->elf_class == 1);   // ELFCLASS32
    REQUIRE(p->elf_data == 1);    // ELFDATA2LSB
    REQUIRE(p->elf_machine == 8); // EM_MIPS

    const auto* ad5x = helix::platform::find("ad5x");
    REQUIRE(ad5x != nullptr);
    const auto* k1 = helix::platform::find("k1");
    REQUIRE(k1 != nullptr);
    REQUIRE(!ad5x->diagnostic_files.empty());
    REQUIRE(!k1->diagnostic_files.empty());
    for (const auto* board : {ad5x, k1}) {
        for (const auto& path : board->diagnostic_files) {
            INFO(path);
            CHECK(std::find(p->diagnostic_files.begin(), p->diagnostic_files.end(), path) !=
                  p->diagnostic_files.end());
        }
    }
    CHECK(p->diagnostic_files.size() ==
          ad5x->diagnostic_files.size() + k1->diagnostic_files.size());
}

TEST_CASE("elf_header_matches checks class, endianness and machine", "[update_checker][platform]") {
    const auto* mips = helix::platform::find("mips");
    REQUIRE(mips != nullptr);

    // 0x7f ELF, class 1, data 1 (LE), e_machine at bytes 18-19.
    uint8_t hdr[20] = {0x7f, 'E', 'L', 'F', 1, 1};
    hdr[18] = 0x08;
    REQUIRE(helix::platform::elf_header_matches(*mips, hdr));

    SECTION("big-endian MIPS is rejected") {
        hdr[5] = 2;
        hdr[18] = 0x00;
        hdr[19] = 0x08;
        REQUIRE_FALSE(helix::platform::elf_header_matches(*mips, hdr));
    }
    SECTION("ARM is rejected") {
        hdr[18] = 0x28;
        REQUIRE_FALSE(helix::platform::elf_header_matches(*mips, hdr));
    }
    SECTION("64-bit is rejected") {
        hdr[4] = 2;
        REQUIRE_FALSE(helix::platform::elf_header_matches(*mips, hdr));
    }
}

TEST_CASE("display_name returns correct strings for known platforms",
          "[update_checker][platform]") {
    // Exact display name strings — changing them breaks debug bundle dashboard parsing.
    REQUIRE(helix::platform::display_name("pi") == "Raspberry Pi");
    REQUIRE(helix::platform::display_name("pi32") == "Raspberry Pi (32-bit)");
    REQUIRE(helix::platform::display_name("x86") == "x86 Desktop");
    REQUIRE(helix::platform::display_name("x86-desktop") == "x86 Linux Desktop (windowed)");
    REQUIRE(helix::platform::display_name("ad5m") == "FlashForge Adventurer 5M");
    REQUIRE(helix::platform::display_name("ad5x") == "FlashForge Adventurer 5X");
    REQUIRE(helix::platform::display_name("mips") == "MIPS (K1 series / AD5X)");
    REQUIRE(helix::platform::display_name("k1") == "Creality K1");
    REQUIRE(helix::platform::display_name("k2") == "Creality K2");
    REQUIRE(helix::platform::display_name("cc1") == "Elegoo Centauri Carbon");
    REQUIRE(helix::platform::display_name("snapmaker-u1") == "Snapmaker U1");
    REQUIRE(helix::platform::display_name("esp32") == "BTT K-Touch");
    // Unknown keys fall back to the key itself.
    REQUIRE(helix::platform::display_name("unknown-platform") == "unknown-platform");
}

// ============================================================================
// Zip integrity verification (prestonbrown/helixscreen#993)
//
// Release archives ship as .zip, and `unzip -t` support depends on the
// firmware's BusyBox vintage. Verified on-device:
//
//   BusyBox 1.29.3 (FlashForge AD5M)    no -t: "invalid option -- 't'"
//   BusyBox 1.31.1 (Creality K1)        no -t: "invalid option -- 't'"
//   BusyBox 1.36.1 (Elegoo Centauri)    -t present and correct
//   info-zip 6.00  (Debian/Pi/desktop)  -t present and correct
//
// Using `unzip -t` as the primary check therefore failed every AD5M and K1
// update on an intact download ("Error: Corrupt download").
// verify_zip_integrity() prefers python3's zipfile.testzip(), which behaves
// identically everywhere.
//
// NOTE: the Unverifiable path (python present but built without zlib, as on the
// AD5M, or no tools at all) cannot be exercised here -- verify_zip_integrity
// resolves python3/unzip from absolute system directories, so a test cannot
// shadow them via PATH. That path is covered by the installer's bats suite
// ("python has no zlib (AD5M)") and was verified on the device itself.
// ============================================================================

namespace {

/// True when a python3 capable of building zip fixtures is on this system.
bool zip_fixture_tooling_available() {
    return std::system("python3 -c 'import zipfile, zlib' >/dev/null 2>&1") == 0;
}

/// Run a python snippet with `path` as argv[1]. Returns true on exit 0.
bool run_python_fixture(const std::string& script, const std::string& path) {
    // Fixture construction only — the code under test never uses a shell.
    std::string cmd = "python3 -c \"" + script + "\" '" + path + "' >/dev/null 2>&1";
    return std::system(cmd.c_str()) == 0;
}

/// Build a zip containing one deflated, incompressible member.
bool make_valid_zip(const std::string& path) {
    return run_python_fixture("import os,sys,zipfile;"
                              "z=zipfile.ZipFile(sys.argv[1],'w',zipfile.ZIP_DEFLATED);"
                              "z.writestr('bin/helix-screen', b'\\x7fELF'+os.urandom(65536));"
                              "z.close()",
                              path);
}

/// Flip a byte in the middle of the compressed payload. The archive stays
/// structurally valid, so only a real per-entry CRC test can catch it — this is
/// exactly what BusyBox 1.36's no-op `-t` waves through.
bool corrupt_zip_payload(const std::string& path) {
    return run_python_fixture("import sys;"
                              "p=sys.argv[1];"
                              "d=bytearray(open(p,'rb').read());"
                              "d[len(d)//2]^=0xFF;"
                              "open(p,'wb').write(bytes(d))",
                              path);
}

/// Truncate the file, destroying the end-of-central-directory record.
bool truncate_zip(const std::string& path) {
    return run_python_fixture("import sys;"
                              "p=sys.argv[1];"
                              "d=open(p,'rb').read();"
                              "open(p,'wb').write(d[:len(d)//2])",
                              path);
}

/// The zip fixtures of one run of a test, under a directory of that run's own.
/// The processes of a parallel run share /tmp. At one fixed path a second
/// process rebuilds or removes the fixture between the first one's write and
/// its read, and the first reads the second's archive.
class ZipFixtureDir {
  public:
    explicit ZipFixtureDir(const char* tag) : dir_(make_temp_dir(tag)) {}
    ZipFixtureDir(const ZipFixtureDir&) = delete;
    ZipFixtureDir& operator=(const ZipFixtureDir&) = delete;
    ~ZipFixtureDir() {
        remove_dir(dir_);
    }
    /// The directory, or "" when it could not be made.
    const std::string& dir() const {
        return dir_;
    }
    std::string zip(const char* name) const {
        return dir_ + "/" + name + ".zip";
    }

  private:
    std::string dir_;
};

} // namespace

// With python3 present the answer is always definitive: Unverifiable is
// reserved for systems with neither python3 nor unzip, where the caller falls
// back to SHA256.
TEST_CASE("verify_zip_integrity tells an intact zip from a damaged one",
          "[update_checker][zip][993]") {
    if (!zip_fixture_tooling_available()) {
        SKIP("python3 with zipfile/zlib required to build zip fixtures");
    }
    ZipFixtureDir fixture("helix_zip_integrity");
    REQUIRE(!fixture.dir().empty());
    enum class Damage { None, Crc, Truncate, Html, Empty, Missing };
    struct Row {
        const char* name;
        Damage damage;
        UpdateChecker::ZipIntegrity expected;
    };
    const Row rows[] = {
        {"an intact zip", Damage::None, UpdateChecker::ZipIntegrity::Ok},
        // Structurally intact: only a per-entry CRC test catches it, not
        // `unzip -t` on BusyBox 1.36
        {"a CRC-corrupt zip", Damage::Crc, UpdateChecker::ZipIntegrity::Corrupt},
        {"a truncated zip", Damage::Truncate, UpdateChecker::ZipIntegrity::Corrupt},
        // What a CDN 404/504 leaves on disk (#993)
        {"an HTML error page saved as .zip", Damage::Html, UpdateChecker::ZipIntegrity::Corrupt},
        {"an empty file", Damage::Empty, UpdateChecker::ZipIntegrity::Corrupt},
        {"a missing file", Damage::Missing, UpdateChecker::ZipIntegrity::Corrupt},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            const auto path = fixture.zip("integrity");
            switch (r.damage) {
            case Damage::None:
                REQUIRE(make_valid_zip(path));
                break;
            case Damage::Crc:
                REQUIRE(make_valid_zip(path));
                REQUIRE(corrupt_zip_payload(path));
                break;
            case Damage::Truncate:
                REQUIRE(make_valid_zip(path));
                REQUIRE(truncate_zip(path));
                break;
            case Damage::Html:
                std::ofstream(path)
                    << "<!DOCTYPE html><html><body>504 Gateway Timeout</body></html>";
                break;
            case Damage::Empty:
                std::ofstream{path};
                break;
            case Damage::Missing:
                break;
            }
            CHECK(UpdateChecker::verify_zip_integrity(path) == r.expected);
        }
    }
}

// ============================================================================
// Zip member extraction / tool availability
//
// Not every platform ships `unzip`: the Creality K2's OpenWrt firmware has no
// unzip binary and no BusyBox unzip applet, only python3 with zipfile+zlib.
//
// NOTE: these tests exercise whichever tool the host actually has (unzip on
// dev/CI machines). The python fallback cannot be forced here — the
// implementation resolves tools from absolute system directories, so a test
// cannot shadow them via PATH. That branch was verified on K2 hardware.
// ============================================================================

TEST_CASE("available_zip_tool finds a usable tool on this system", "[update_checker][zip]") {
    // A dev/CI host has unzip, python3, or both; None would mean zip releases
    // are uninstallable here.
    REQUIRE(UpdateChecker::available_zip_tool() != UpdateChecker::ZipTool::None);
}

TEST_CASE("extract_zip_member extracts one member, executable, and only if present",
          "[update_checker][zip]") {
    if (!zip_fixture_tooling_available()) {
        SKIP("python3 with zipfile/zlib required to build zip fixtures");
    }
    ZipFixtureDir fixture("helix_zip_extract");
    REQUIRE(!fixture.dir().empty());
    const auto zip = fixture.zip("extract");
    const std::string dir = fixture.dir() + "/extract";
    REQUIRE(mkdir(dir.c_str(), 0750) == 0);

    SECTION("the member's exact contents") {
        REQUIRE(run_python_fixture("import sys,zipfile;"
                                   "z=zipfile.ZipFile(sys.argv[1],'w',zipfile.ZIP_DEFLATED);"
                                   "z.writestr('helixscreen/install.sh','#!/bin/sh\\necho hi\\n');"
                                   "z.close()",
                                   zip));
        REQUIRE(UpdateChecker::extract_zip_member(zip, dir, "helixscreen/install.sh") == 0);
        std::ifstream f(dir + "/helixscreen/install.sh");
        REQUIRE(f.good());
        CHECK(std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()) ==
              "#!/bin/sh\necho hi\n");
    }
    // The updater runs install.sh or bin/helix-screen straight after extraction.
    // Stored with no mode bits at all, the hostile case: zipfile.extract() alone
    // would leave it 0600.
    SECTION("an extracted installer is executable") {
        REQUIRE(run_python_fixture("import sys,zipfile;"
                                   "z=zipfile.ZipFile(sys.argv[1],'w',zipfile.ZIP_DEFLATED);"
                                   "z.writestr('bin/helix-screen','#!/bin/sh\\nexit 0\\n');"
                                   "z.close()",
                                   zip));
        REQUIRE(UpdateChecker::extract_zip_member(zip, dir, "bin/helix-screen") == 0);
        CHECK(access((dir + "/bin/helix-screen").c_str(), X_OK) == 0);
    }
    SECTION("a member that is not in the archive fails") {
        REQUIRE(make_valid_zip(zip));
        CHECK(UpdateChecker::extract_zip_member(zip, dir, "no/such/member") != 0);
    }
}

// ============================================================================
// release_info.json self-repair (prestonbrown/helixscreen#993)
// ============================================================================
//
// Moonraker's type:web updater downloads the release asset named by
// release_info.json's asset_name. A missing or stale name makes Moonraker fall
// back to the alphabetically-FIRST asset on the release -- never a zip -- and
// extraction dies with "File is not a zip file", blocking the very update that
// would repair it. UpdateChecker::repair_release_info() re-derives asset_name
// from the platform key at every boot.

namespace {

std::string expected_asset_name() {
    return "helixscreen-" + helix::platform::current_key() + ".zip";
}

// Read a whole file; returns "" when it cannot be opened.
std::string read_all(const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open())
        return "";
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

nlohmann::json read_json(const std::string& path) {
    std::ifstream in(path);
    REQUIRE(in.is_open());
    return nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
}

// Make <root> look like a deployed install so repair_release_info() is willing
// to CREATE a missing release_info.json there.
void make_deployed_layout(const std::string& root) {
    REQUIRE(mkdir((root + "/bin").c_str(), 0755) == 0);
    create_file(root + "/bin/helix-screen", "#!/bin/sh\nexit 0\n", true);
}

} // anonymous namespace

TEST_CASE("repair_release_info: empty install root is a no-op", "[update_checker][release_info]") {
    // Bind-mounted layouts resolve to "". Must not crash, must not guess a path.
    REQUIRE(UpdateChecker::repair_release_info("") == UpdateChecker::ReleaseInfoRepair::Absent);
}

TEST_CASE("repair_release_info: missing file in a non-deployed tree is left alone",
          "[update_checker][release_info]") {
    // A dev build resolves its install root to the SOURCE CHECKOUT. Creating the
    // file whenever it is absent would drop an untracked release_info.json into
    // the repo on every run.
    auto tmp = make_temp_dir("helix_relinfo_nodeploy");
    REQUIRE(!tmp.empty());

    REQUIRE(UpdateChecker::repair_release_info(tmp) == UpdateChecker::ReleaseInfoRepair::Absent);
    REQUIRE_FALSE(std::filesystem::exists(tmp + "/release_info.json"));

    remove_dir(tmp);
}

TEST_CASE("repair_release_info: missing file in a deployed install is created",
          "[update_checker][release_info]") {
    auto tmp = make_temp_dir("helix_relinfo_missing");
    REQUIRE(!tmp.empty());
    make_deployed_layout(tmp);

    REQUIRE(UpdateChecker::repair_release_info(tmp) == UpdateChecker::ReleaseInfoRepair::Repaired);

    auto j = read_json(tmp + "/release_info.json");
    REQUIRE(j.is_object());
    CHECK(j["asset_name"].get<std::string>() == expected_asset_name());
    CHECK(j["project_name"].get<std::string>() == "helixscreen");
    CHECK(j["project_owner"].get<std::string>() == "prestonbrown");
    // No prior version to preserve -- reconstructed from the running build.
    REQUIRE(j.contains("version"));
    CHECK(j["version"].get<std::string>().rfind("v", 0) == 0);

    remove_dir(tmp);
}

// A release_info.json that is empty, cut short, not an object, or names no
// (or the wrong, or a non-string) asset gets this platform's asset_name back,
// and every other field it held survives: one field is repaired, the file is
// not reset.
TEST_CASE("repair_release_info: a bad file gets this platform's asset_name",
          "[update_checker][release_info]") {
    const std::string wrong = expected_asset_name() == "helixscreen-ad5m.zip"
                                  ? "helixscreen-k1.zip"
                                  : "helixscreen-ad5m.zip";
    const std::string fields = R"("project_name":"helixscreen","project_owner":"prestonbrown",)"
                               R"("version":"v0.99.84")";
    struct Row {
        const char* name;
        std::string content;
        nlohmann::json kept; // fields that must survive the repair
    };
    const Row rows[] = {
        {"empty file", "", nlohmann::json::object()},
        // A power cut mid-write: a real half-object
        {"truncated JSON",
         "{\"project_name\":\"helixscreen\",\"asset_na",
         {{"project_name", "helixscreen"}}},
        // Parses, but every field lookup on it would be a type error
        {"valid JSON that is not an object", "[\"helixscreen\"]", nlohmann::json::object()},
        {"asset_name absent",
         "{" + fields + R"(,"extra_key":"keep me"})",
         {{"version", "v0.99.84"},
          {"project_name", "helixscreen"},
          {"project_owner", "prestonbrown"},
          {"extra_key", "keep me"}}},
        // Matches no asset on the release, so Moonraker grabs ad5m.sym.zst
        {"asset_name for the wrong platform",
         "{" + fields + R"(,"asset_name":")" + wrong + R"("})",
         {{"version", "v0.99.84"}}},
        {"empty asset_name", R"({"asset_name":""})", nlohmann::json::object()},
        {"null asset_name", R"({"asset_name":null})", nlohmann::json::object()},
        {"numeric asset_name", R"({"asset_name":42})", nlohmann::json::object()},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            auto tmp = make_temp_dir("helix_relinfo_bad");
            REQUIRE(!tmp.empty());
            const std::string path = tmp + "/release_info.json";
            create_file(path, r.content);

            REQUIRE(UpdateChecker::repair_release_info(tmp) ==
                    UpdateChecker::ReleaseInfoRepair::Repaired);
            auto j = read_json(path);
            REQUIRE(j.is_object());
            CHECK(j["asset_name"].get<std::string>() == expected_asset_name());
            for (const auto& [key, value] : r.kept.items()) {
                INFO("kept: " << key);
                CHECK(j[key] == value);
            }
            remove_dir(tmp);
        }
    }
}

TEST_CASE("repair_release_info: a correct file is not rewritten",
          "[update_checker][release_info]") {
    // No boot-time disk churn, and it keeps the repair log line diagnostic:
    // if it appears in a field log, something really was wrong.
    auto tmp = make_temp_dir("helix_relinfo_correct");
    REQUIRE(!tmp.empty());
    const std::string path = tmp + "/release_info.json";

    // Deliberately pretty-printed with a trailing newline: a rewrite emits a
    // compact dump, so byte-identity alone would catch a stray write.
    const std::string original = "{\n    \"asset_name\": \"" + expected_asset_name() +
                                 "\",\n    \"project_name\": \"helixscreen\",\n"
                                 "    \"project_owner\": \"prestonbrown\",\n"
                                 "    \"version\": \"v0.99.103\"\n}\n";
    create_file(path, original);

    // Backdate the mtime an hour so any rewrite is unmistakable regardless of
    // filesystem timestamp granularity.
    const auto backdated = std::filesystem::last_write_time(path) - std::chrono::hours(1);
    std::filesystem::last_write_time(path, backdated);

    REQUIRE(UpdateChecker::repair_release_info(tmp) == UpdateChecker::ReleaseInfoRepair::NotNeeded);

    // Extra parens on purpose: they suppress Catch2's expression decomposition,
    // which would otherwise try to stream a file_time_type. libc++ gives that
    // clock an __int128 rep, and ostream has no unambiguous operator<< for it —
    // the macOS build fails to compile, not to assert. Comparing as a plain bool
    // keeps the check and costs only the operand values in the failure message.
    CHECK((std::filesystem::last_write_time(path) == backdated));
    CHECK(read_all(path) == original);
    // And no temp file was left lying next to it.
    CHECK_FALSE(std::filesystem::exists(path + ".tmp"));

    remove_dir(tmp);
}

TEST_CASE("repair_release_info: writing through a symlink preserves the link (#1176)",
          "[update_checker][release_info][regression]") {
    // The installer symlinks install-dir files out to printer_data, and that
    // link is the only thing keeping them alive through a Moonraker one-click
    // update (rmtree unlinks a symlink rather than following it). rename(2) onto
    // a symlink replaces THE SYMLINK -- so an atomic write that skips
    // canonicalisation silently converts the link into a regular file and
    // strands it in the doomed directory. Content assertions cannot see this:
    // the JSON round-trips perfectly either way.
    auto install = make_temp_dir("helix_relinfo_link_install");
    auto real = make_temp_dir("helix_relinfo_link_real");
    REQUIRE(!install.empty());
    REQUIRE(!real.empty());

    const std::string real_file = real + "/release_info.json";
    const std::string link_path = install + "/release_info.json";
    create_file(real_file, R"({"project_name":"helixscreen","version":"v0.99.84"})");

    std::error_code ec;
    std::filesystem::create_symlink(real_file, link_path, ec);
    REQUIRE_FALSE(ec);
    REQUIRE(std::filesystem::is_symlink(link_path));

    REQUIRE(UpdateChecker::repair_release_info(install) ==
            UpdateChecker::ReleaseInfoRepair::Repaired);

    // The link must survive. Without symlink resolution this is a regular file.
    CHECK(std::filesystem::is_symlink(link_path));
    // ...and the write must have landed on the far side of it, not beside it.
    auto j = read_json(real_file);
    REQUIRE(j.is_object());
    CHECK(j["asset_name"].get<std::string>() == expected_asset_name());
    CHECK(j["version"].get<std::string>() == "v0.99.84");

    CHECK_FALSE(std::filesystem::exists(link_path + ".tmp"));
    CHECK_FALSE(std::filesystem::exists(real_file + ".tmp"));

    remove_dir(install);
    remove_dir(real);
}

TEST_CASE("repair_release_info: an unwritable install dir fails softly",
          "[update_checker][release_info]") {
    // Read-only rootfs / root-owned install dir. A failed repair must never be
    // fatal -- the app boots, self-update just stays broken until the installer
    // is re-run.
    if (geteuid() == 0) {
        SKIP("running as root: directory permissions are not enforced");
    }
    auto tmp = make_temp_dir("helix_relinfo_ro");
    REQUIRE(!tmp.empty());
    const std::string path = tmp + "/release_info.json";
    const std::string original = R"({"asset_name":"helixscreen-wrong.zip"})";
    create_file(path, original);
    REQUIRE(chmod(tmp.c_str(), 0555) == 0);

    CHECK(UpdateChecker::repair_release_info(tmp) == UpdateChecker::ReleaseInfoRepair::Failed);
    // The original is left intact rather than truncated.
    CHECK(read_all(path) == original);

    REQUIRE(chmod(tmp.c_str(), 0755) == 0);
    remove_dir(tmp);
}

// ============================================================================
// Channel version relation (drives the downgrade path)
// ============================================================================
//
// compare_channel_version() replaced a strict `latest > current` test. That
// rule was correct while every install tracked one ever-advancing line, and
// wrong the moment channels became user-selectable: someone who ran the devel
// track and switched back to stable is AHEAD of the channel they now want, so
// "offer only if newer" reports "Already up to date" forever and leaves them
// with no way back short of a manual reinstall.

TEST_CASE("compare_channel_version: channel ahead is an ordinary update",
          "[update_checker][version][channel]") {
    CHECK(compare_channel_version("1.0.0", "1.1.0") == ChannelVersionRelation::Newer);
    CHECK(compare_channel_version("1.0.0", "1.0.1") == ChannelVersionRelation::Newer);
    CHECK(compare_channel_version("1.0.0", "2.0.0") == ChannelVersionRelation::Newer);
    CHECK(compare_channel_version("0.99.111", "1.0.0") == ChannelVersionRelation::Newer);
    // Components are ordered numerically, not lexicographically ("99" > "100").
    CHECK(compare_channel_version("99.99.99", "100.0.0") == ChannelVersionRelation::Newer);
}

TEST_CASE("compare_channel_version: channel behind is reported, not swallowed",
          "[update_checker][version][channel]") {
    // The devel-to-stable switch: installed 1.1.x, stable serves 1.0.x.
    CHECK(compare_channel_version("1.1.0", "1.0.4") == ChannelVersionRelation::Older);
    CHECK(compare_channel_version("2.0.0", "1.9.9") == ChannelVersionRelation::Older);
    CHECK(compare_channel_version("1.0.1", "1.0.0") == ChannelVersionRelation::Older);
}

TEST_CASE("compare_channel_version: equal versions are Same, not Newer or Older",
          "[update_checker][version][channel]") {
    CHECK(compare_channel_version("1.0.0", "1.0.0") == ChannelVersionRelation::Same);
    CHECK(compare_channel_version("2.5.3", "2.5.3") == ChannelVersionRelation::Same);
    // Pre-1.0 versions, which is the entire shipped history so far.
    CHECK(compare_channel_version("0.0.1", "0.0.1") == ChannelVersionRelation::Same);
}

TEST_CASE("compare_channel_version: unparseable versions do nothing",
          "[update_checker][version][channel]") {
    // Must not be reported as Older -- a garbled manifest would otherwise offer
    // the whole fleet a "switch" to a version that does not exist.
    CHECK(compare_channel_version("1.0.0", "") == ChannelVersionRelation::Unknown);
    CHECK(compare_channel_version("", "1.0.0") == ChannelVersionRelation::Unknown);
    CHECK(compare_channel_version("1.0.0", "not-a-version") == ChannelVersionRelation::Unknown);
    // Garbled on the installed side too: a corrupt version.h must not offer a
    // "downgrade" to whatever the channel happens to serve.
    CHECK(compare_channel_version("invalid", "1.0.0") == ChannelVersionRelation::Unknown);
    CHECK(compare_channel_version("", "") == ChannelVersionRelation::Unknown);
}

TEST_CASE("compare_channel_version: prerelease suffixes order by precedence",
          "[update_checker][version][channel]") {
    // The beta lane lives entirely inside one x.y.z, so the suffix is the only
    // thing that distinguishes two builds on it.
    CHECK(compare_channel_version("1.1.0-dev1", "1.1.0-dev2") == ChannelVersionRelation::Newer);
    CHECK(compare_channel_version("1.1.0-beta.2", "1.1.0-beta.11") ==
          ChannelVersionRelation::Newer);
    CHECK(compare_channel_version("1.1.0-beta.11", "1.1.0-beta.2") ==
          ChannelVersionRelation::Older);
    CHECK(compare_channel_version("1.1.0-beta.1", "1.1.0-beta.1") == ChannelVersionRelation::Same);

    // The stable cut outranks every beta of the same triple, and a channel
    // serving a beta of the version already installed is behind it.
    CHECK(compare_channel_version("1.0.0-beta", "1.0.0") == ChannelVersionRelation::Newer);
    CHECK(compare_channel_version("1.1.0", "1.1.0-rc.1") == ChannelVersionRelation::Older);
}

// ============================================================================
// GitHub-fallback asset selection (drives self-update on the fallback path)
// ============================================================================
//
// A release carries one tarball per platform key, and some keys are prefixes
// of others (x86 and x86-desktop). Selection must anchor the version's 'v'
// directly after this build's platform key, or the shorter key grabs the
// longer platform's tarball. The host test build reports platform "pi"; the
// decoy below extends it exactly the way x86-desktop extends x86.

TEST_CASE("parse_github_release: a platform prefix does not select a longer platform's tarball",
          "[update_checker][github]") {
    const std::string platform = helix::platform::current_key();
    // "pi" on a host test build; the test only needs SOME known key.
    REQUIRE_FALSE(platform.empty());

    const std::string mine = platform_tarball("1.2.3");
    const std::string decoy = "helixscreen-" + platform + "-desktop-v0.99.0.tar.gz";
    // Decoy first: it also sorts first alphabetically, which is how the real
    // release listing serves it.
    const std::string body = R"({"tag_name": "v1.2.3", "assets": [)" + asset_json(decoy) + ", " +
                             asset_json(mine) + "]}";

    UpdateChecker::ReleaseInfo info;
    std::string error;
    REQUIRE(helix::parse_github_release(body, info, error));
    CHECK(info.version == "1.2.3");
    REQUIRE_FALSE(info.download_url.empty());
    CHECK(info.download_url.find(mine) != std::string::npos);
    CHECK(info.download_url.find(decoy) == std::string::npos);

    SECTION("only the longer platform's tarball present: no asset, not the wrong one") {
        // A wrong-platform tarball bricks the device it lands on; an empty
        // download_url leaves the update unavailable instead.
        const std::string only_decoy =
            R"({"tag_name": "v1.2.3", "assets": [)" + asset_json(decoy) + "]}";
        UpdateChecker::ReleaseInfo sparse;
        REQUIRE(helix::parse_github_release(only_decoy, sparse, error));
        CHECK(sparse.download_url.empty());
    }
}

TEST_CASE("ReleaseInfo::is_downgrade defaults to false", "[update_checker][channel]") {
    // Every construction site that does not explicitly mark a downgrade must
    // produce a normal update, or the install path starts asking for
    // confirmation on ordinary upgrades.
    UpdateChecker::ReleaseInfo info;
    CHECK_FALSE(info.is_downgrade);
}

// ============================================================================
// Download worker lifetime — the LVGL thread must never wait on it
//
// A Snapmaker U1 user reported in-app updates "always froze and required a
// reboot for the screen to respond again". start_download() joined the download
// thread on the LVGL thread, and the worker sits inside libhv's SYNCHRONOUS
// requests::downloadFile() whose req->timeout is 3600 seconds with no abort
// hook (lib/libhv/http/client/requests.h). Cancelling only sets a flag the
// worker reads AFTER downloadFile() returns, while the modal immediately resets
// the status to Idle — so "Install -> Cancel -> Install" walked straight past
// the DownloadStatus guard and into an hour-long join on the UI thread.
// ============================================================================

namespace {

/// A loopback TCP listener that accepts connections and then never answers.
///
/// Reproduces the production stall exactly: libhv connects, sends the GET and
/// blocks waiting for a response header that never comes. Nothing else in the
/// test suite can put the download worker into that state, and a worker that
/// finished on its own would make every assertion below vacuous.
///
/// `arm_release_after()` is what keeps a REGRESSION from hanging the whole
/// suite: the socket is closed after a bounded delay, so a build that still
/// blocks on the UI thread finishes late (and fails the elapsed-time
/// assertion) instead of never finishing at all.
class StalledHttpServer {
  public:
    StalledHttpServer() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        int one = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(listen_fd_, 4) == 0);
        socklen_t len = sizeof(addr);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port_ = ntohs(addr.sin_port);
        accept_thread_ = std::thread([this] { accept_loop(); });
    }

    ~StalledHttpServer() {
        cancel_armed_release();
        release();
    }

    StalledHttpServer(const StalledHttpServer&) = delete;
    StalledHttpServer& operator=(const StalledHttpServer&) = delete;

    std::string url() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/helixscreen-update.tar.gz";
    }

    /// True once libhv has actually connected, i.e. the worker is parked in
    /// downloadFile(). Every "a worker is still running" assertion is gated on
    /// this so none of them can pass against an already-finished worker.
    bool connected() const {
        return connected_.load();
    }

    /// Close the socket after `delay`, unless cancel_armed_release() runs first.
    void arm_release_after(std::chrono::milliseconds delay) {
        release_thread_ = std::thread([this, delay] {
            std::unique_lock<std::mutex> lk(arm_mu_);
            arm_cv_.wait_for(lk, delay, [this] { return arm_cancel_; });
            const bool cancelled = arm_cancel_;
            lk.unlock();
            if (!cancelled) {
                release();
            }
        });
    }

    void cancel_armed_release() {
        {
            std::lock_guard<std::mutex> lk(arm_mu_);
            arm_cancel_ = true;
        }
        arm_cv_.notify_all();
        if (release_thread_.joinable()) {
            release_thread_.join();
        }
    }

    /// Close everything so a blocked downloadFile() unwinds. Idempotent.
    void release() {
        if (released_.exchange(true)) {
            return;
        }
        stop_.store(true);
        if (accept_thread_.joinable()) {
            accept_thread_.join();
        }
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
        std::lock_guard<std::mutex> lk(mu_);
        for (int fd : conns_) {
            ::shutdown(fd, SHUT_RDWR);
            ::close(fd);
        }
        conns_.clear();
    }

  private:
    void accept_loop() {
        while (!stop_.load()) {
            struct pollfd pfd {};
            pfd.fd = listen_fd_;
            pfd.events = POLLIN;
            const int pr = ::poll(&pfd, 1, 20);
            if (pr <= 0) {
                continue;
            }
            const int fd = ::accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) {
                continue;
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                conns_.push_back(fd);
            }
            connected_.store(true);
        }
    }

    int listen_fd_ = -1;
    int port_ = 0;
    std::thread accept_thread_;
    std::thread release_thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> connected_{false};
    std::atomic<bool> released_{false};
    std::mutex mu_;
    std::vector<int> conns_;
    std::mutex arm_mu_;
    std::condition_variable arm_cv_;
    bool arm_cancel_ = false;
};

/// Poll `pred` until it is true or `limit` elapses.
template <typename Pred> bool wait_until_true(Pred pred, std::chrono::milliseconds limit) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

/// Common preamble for the stall tests: an idle printer, an initialised
/// checker, and a seeded release pointing at `server`.
void arm_stalled_download(UpdateChecker& checker, StalledHttpServer& server) {
    // update_install_suppressed() returns from start_download() before anything
    // else, so on a suppressed tree every assertion below would pass vacuously.
    REQUIRE_FALSE(update_install_suppressed());

    auto& state = get_printer_state();
    state.init_subjects(false);
    drive_lifecycle(state, "standby", PrintStartPhase::IDLE);
    REQUIRE(state.print_state().get_print_lifecycle() == PrintState::Idle);

    checker.init();
    UpdateCheckerTestAccess::seed_available_update(checker, "9.9.9", server.url());

    checker.start_download();

    // The load-bearing precondition: libhv is really parked in downloadFile().
    REQUIRE(wait_until_true([&] { return server.connected(); }, std::chrono::seconds(10)));
    REQUIRE(checker.download_in_flight());
}

} // namespace

TEST_CASE_METHOD(GlobalPrintStateFixture,
                 "UpdateChecker start_download does not block on a still-running worker",
                 "[update_checker][download][reentry][slow]") {
    auto& checker = UpdateChecker::instance();
    StalledHttpServer server;
    arm_stalled_download(checker, server);

    // Reproduce the reported trap. cancel_download() only sets a flag that the
    // worker reads after downloadFile() returns, and
    // UpdatesSettingsOverlay::hide_update_download_modal() immediately resets the
    // status to Idle. The enum now says "nothing is happening" while the worker
    // is still inside an hour-long blocking call.
    checker.cancel_download();
    checker.report_download_status(UpdateChecker::DownloadStatus::Idle, 0, "");
    REQUIRE(checker.get_download_status() == UpdateChecker::DownloadStatus::Idle);
    REQUIRE(checker.download_in_flight()); // the enum lies; worker liveness does not

    // Safety net so a regression fails instead of hanging the suite for an hour.
    server.arm_release_after(std::chrono::seconds(4));

    const auto t0 = std::chrono::steady_clock::now();
    checker.start_download(); // ran on the LVGL thread in production
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    server.cancel_armed_release();

    // The whole bug: this call used to join() the live worker. Anything near
    // the 4s release delay means it waited on the worker rather than refusing.
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() < 1000);

    // ...and the refusal must be visible. Every early return from
    // start_download() has to leave a status behind: the modal binds every
    // container to a NON-ZERO download_status, so returning at Idle leaves a
    // dialog with no content and no buttons.
    CHECK(checker.get_download_status() == UpdateChecker::DownloadStatus::Error);
    CHECK(checker.get_download_error().find("still finishing") != std::string::npos);

    server.release();
    CHECK(wait_until_true([&] { return !checker.download_in_flight(); }, std::chrono::seconds(20)));
    checker.clear_cache();
    helix::ui::UpdateQueue::instance().drain();
    checker.shutdown();
}

TEST_CASE_METHOD(GlobalPrintStateFixture,
                 "UpdateChecker shutdown returns promptly with a download in flight",
                 "[update_checker][download][shutdown][slow]") {
    auto& checker = UpdateChecker::instance();
    StalledHttpServer server;
    arm_stalled_download(checker, server);

    // Same safety net: without the fix shutdown() joins the stuck worker, so
    // the only thing that ever ends it is the socket closing.
    server.arm_release_after(std::chrono::seconds(6));

    const auto t0 = std::chrono::steady_clock::now();
    checker.shutdown();
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    server.cancel_armed_release();

    // Quitting or restarting mid-download must not wait on libhv.
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() < 2500);

    // Giving up on the join must not leak the thread past the test: once the
    // socket closes the worker still has to unwind.
    server.release();
    CHECK(wait_until_true([&] { return !checker.download_in_flight(); }, std::chrono::seconds(20)));
    checker.clear_cache();
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(GlobalPrintStateFixture,
                 "UpdateChecker a download abandoned by shutdown stays abandoned across a re-init",
                 "[update_checker][download][shutdown][slow]") {
    auto& checker = UpdateChecker::instance();
    StalledHttpServer server;
    arm_stalled_download(checker, server);

    // The worker is parked in the transfer, so the reap gives up and detaches it.
    checker.shutdown();
    REQUIRE(checker.download_in_flight());

    // A new printer session starts in this process. init() clears the checker's
    // own shutdown and cancel flags; that must not revive the abandoned worker.
    checker.init();
    server.release();
    CHECK(wait_until_true([&] { return !checker.download_in_flight(); }, std::chrono::seconds(20)));
    helix::ui::UpdateQueue::instance().drain();

    // An abandoned worker reports nothing on the re-initialized checker: the status
    // is the Idle that shutdown() left, not the failure of its dropped transfer.
    CHECK(checker.get_download_status() == UpdateChecker::DownloadStatus::Idle);
    checker.clear_cache();
    checker.shutdown();
}

TEST_CASE_METHOD(GlobalPrintStateFixture,
                 "UpdateChecker shutdown abandons a worker that is verifying within its bound",
                 "[update_checker][download][shutdown][slow]") {
    auto& checker = UpdateChecker::instance();
    checker.init();

    // A worker between its transfer and the install reads nothing of the
    // checker, so shutdown() need not wait for it: past its one-second bound
    // the worker is abandoned, and it stops at its next check.
    auto release = std::make_shared<std::promise<void>>();
    auto outcome = std::make_shared<std::atomic<int>>(0);
    const auto gate = release->get_future().share();
    UpdateCheckerTestAccess::arm_tail_worker(checker, [gate, outcome](const auto& worker) {
        gate.wait();
        // What the real worker does at its next check after a slow step.
        outcome->store(worker->abandoned.load() ? 1 : 2);
    });
    const auto worker = UpdateCheckerTestAccess::live_worker(checker);
    REQUIRE(worker);
    REQUIRE(checker.download_in_flight());

    std::thread releaser([release]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(4000));
        release->set_value();
    });
    const auto started = std::chrono::steady_clock::now();
    checker.shutdown();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    // Back after its bound and well before the worker ended, with the worker
    // still busy and told to stop both ways.
    CHECK(elapsed < std::chrono::milliseconds(3000));
    CHECK(checker.download_in_flight());
    CHECK(UpdateCheckerTestAccess::cancelled(*worker));
    releaser.join();
    CHECK(wait_until_true([&] { return !checker.download_in_flight(); }, std::chrono::seconds(5)));
    CHECK(outcome->load() == 1);
}

TEST_CASE("UpdateChecker download_in_flight ends with the worker body and not the worker state",
          "[update_checker][download]") {
    auto& checker = UpdateChecker::instance();
    checker.init();
    CHECK_FALSE(checker.download_in_flight());

    // The worker is held in its body until the first question is asked. With
    // an empty body it may already have ended, and the answer is then left to
    // the scheduler.
    auto release = std::make_shared<std::promise<void>>();
    const auto gate = release->get_future().share();
    UpdateCheckerTestAccess::arm_tail_worker(checker, [gate](const auto&) { gate.wait(); });
    const auto worker = UpdateCheckerTestAccess::live_worker(checker);
    REQUIRE(worker);
    CHECK(checker.download_in_flight());
    release->set_value();

    // Wait on the worker's own flag, then ask the function under test once,
    // while the worker's state is still held.
    REQUIRE(wait_until_true([&] { return !worker->active.load(); }, std::chrono::seconds(5)));
    CHECK(UpdateCheckerTestAccess::live_worker(checker) == worker);
    CHECK_FALSE(checker.download_in_flight());
}

TEST_CASE("The install suppression reason follows HELIX_DISABLE_AUTO_UPDATES",
          "[update_checker][installer]") {
    // A set flag names itself. A value that says no leaves the platform default
    // to answer, and that answer does not call the flag set.
    // updates_externally_managed() reads the environment on its first call and
    // keeps that answer for the process, so settle it on the environment this
    // process started with, before this case changes the variable.
    (void)updates_externally_managed();
    ScopedEnv on("HELIX_DISABLE_AUTO_UPDATES", "1");
    const char* with_flag = UpdateCheckerTestAccess::install_suppression_reason();
    REQUIRE(with_flag != nullptr);
    CHECK(std::string(with_flag).find("HELIX_DISABLE_AUTO_UPDATES is set") != std::string::npos);

    ScopedEnv off("HELIX_DISABLE_AUTO_UPDATES", "0");
    const char* without_flag = UpdateCheckerTestAccess::install_suppression_reason();
    REQUIRE(without_flag != nullptr);
    CHECK(std::string(without_flag).find("HELIX_DISABLE_AUTO_UPDATES is set") == std::string::npos);
}

TEST_CASE("Without a cached release the install plan and the download worker carry one version",
          "[update_checker][download]") {
    auto& checker = UpdateChecker::instance();
    checker.init();
    const auto saved = UpdateCheckerTestAccess::take_cached_release(checker);

    const auto plan = UpdateCheckerTestAccess::plan_for_main_thread(checker);
    const auto worker = UpdateCheckerTestAccess::make_download_worker(checker);

    CHECK(plan.version == "unknown");
    CHECK(worker->plan.version == plan.version);

    UpdateCheckerTestAccess::put_cached_release(checker, saved);
}

TEST_CASE("The download worker carries the GitHub copy of a release the CDN serves",
          "[update_checker][download]") {
    auto& checker = UpdateChecker::instance();
    checker.init();
    const auto saved = UpdateCheckerTestAccess::take_cached_release(checker);
    helix::test::ScopedUpdateUrls urls("helix_mirror_wiring");

    UpdateChecker::ReleaseInfo info;
    info.version = "9.9.9";
    info.tag_name = "v9.9.9";
    info.sha256 = std::string(64, 'a');
    SECTION("a release file on the CDN") {
        info.download_url = "https://releases.helixscreen.org/releases/v9.9.9/helixscreen-pi.zip";
        UpdateCheckerTestAccess::put_cached_release(checker, info);
        const auto worker = UpdateCheckerTestAccess::make_download_worker(checker);
        CHECK(worker->mirror_url ==
              "https://github.com/prestonbrown/helixscreen/releases/download/v9.9.9/"
              "helixscreen-pi.zip");
        CHECK(worker->transfer_cancel != nullptr);
    }
    SECTION("a file from anywhere else") {
        info.download_url = "https://dev.example.com/releases/v9.9.9/helixscreen-pi.zip";
        UpdateCheckerTestAccess::put_cached_release(checker, info);
        CHECK(UpdateCheckerTestAccess::make_download_worker(checker)->mirror_url.empty());
    }

    UpdateCheckerTestAccess::put_cached_release(checker, saved);
}

TEST_CASE("An automatic install a busy machine skips reports Idle",
          "[update_checker][installer][do_install][auto_update]") {
    auto tmp = make_temp_dir("helix_install_busy");
    REQUIRE(!tmp.empty());
    std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh", "#!/bin/sh\ntouch '" + tmp + "/ran'\nexit 0\n", true);
    const std::string tarball = tmp + "/release.tar.gz";
    std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);

    auto& checker = UpdateChecker::instance();
    checker.init();
    ScopedRuntimeConfig scoped_config;
    get_runtime_config()->test_mode = false;
    const std::string prev = helix::app_constants::update::detail::backup_fallback_dir_ref();
    helix::app_constants::update::detail::backup_fallback_dir_ref() = tmp + "/.helixscreen";
    UpdateCheckerTestAccess::set_install_log(checker, tmp + "/install.log");
    UpdateCheckerTestAccess::set_machine_busy_hook(checker, [] { return true; });
    // Something other than Idle, so the report is seen to land.
    checker.report_download_status(UpdateChecker::DownloadStatus::Installing, 100, "");
    REQUIRE(checker.get_download_status() == UpdateChecker::DownloadStatus::Installing);

    // Nothing runs install.sh here: the skip comes first, so this stays in
    // the test process.
    UpdateCheckerTestAccess::do_install_automatic(checker, tarball);

    CHECK(checker.get_download_status() == UpdateChecker::DownloadStatus::Idle);
    CHECK(access((tmp + "/ran").c_str(), F_OK) != 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    UpdateCheckerTestAccess::set_machine_busy_hook(checker, nullptr);
    helix::app_constants::update::detail::backup_fallback_dir_ref() = prev;
    remove_dir(tmp);
}

TEST_CASE("A failed install reports the exit code of install.sh and releases the installing flag",
          "[update_checker][installer][do_install]") {
    auto tmp = make_temp_dir("helix_install_failed_report");
    REQUIRE(!tmp.empty());
    std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh", "#!/bin/sh\nexit 3\n", true);
    const std::string tarball = tmp + "/release.tar.gz";
    std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);

    const pid_t pid = fork();
    if (pid == 0) {
        ScopedRuntimeConfig scoped_config;
        get_runtime_config()->test_mode = false;
        helix::app_constants::update::detail::backup_fallback_dir_ref() = tmp + "/.helixscreen";
        auto& checker = UpdateChecker::instance();
        checker.init();
        UpdateCheckerTestAccess::set_install_log(checker, tmp + "/install.log");
        UpdateCheckerTestAccess::set_restart_action(checker, [] {});
        UpdateCheckerTestAccess::set_status_hold_ms(checker, 0, 0);
        UpdateCheckerTestAccess::do_install(checker, tarball);
        // Zero is a pass; each set bit names what was missing.
        int missing = 0;
        if (checker.get_download_status() != UpdateChecker::DownloadStatus::Error)
            missing |= 1;
        if (checker.get_download_error() != "install.sh returned error code 3")
            missing |= 2;
        if (UpdateCheckerTestAccess::installing(checker))
            missing |= 4;
        _exit(missing);
    }
    REQUIRE(pid > 0);
    int wstatus = 0;
    for (int i = 0; i < 3000 && waitpid(pid, &wstatus, WNOHANG) == 0; ++i)
        usleep(10 * 1000);
    if (waitpid(pid, &wstatus, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &wstatus, 0);
        FAIL("do_install did not return within 30s");
    }
    INFO("child exit " << WEXITSTATUS(wstatus)
                       << " (bits: 1 no Error status, 2 wrong error text, 4 installing flag set)");
    CHECK((WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0));

    remove_dir(tmp);
}

TEST_CASE("A successful install shows Installing then the terminal frames then restarts",
          "[update_checker][installer][do_install][restart]") {
#ifdef HELIX_TEST_TSAN_BUILD
    SKIP("the forked child starts the installer thread, which TSan refuses after a fork");
#endif
    auto tmp = make_temp_dir("helix_install_success_report");
    REQUIRE(!tmp.empty());
    // The installer takes a moment, so Installing is on screen a while.
    std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh", "#!/bin/sh\nsleep 0.3\nexit 0\n", true);
    const std::string tarball = tmp + "/release.tar.gz";
    std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);

    const pid_t pid = fork();
    if (pid == 0) {
        ScopedRuntimeConfig scoped_config;
        get_runtime_config()->test_mode = false;
        helix::app_constants::update::detail::backup_fallback_dir_ref() = tmp + "/.helixscreen";
        helix::app_constants::update::detail::legacy_self_restart_sentinel_ref() =
            tmp + "/helixscreen_self_restart";
        helix::update::detail::sentinel_install_root_ref() = tmp + "/opt/helixscreen";
        auto& checker = UpdateChecker::instance();
        checker.init();
        UpdateCheckerTestAccess::set_install_log(checker, tmp + "/install.log");
        // The holds are what put each frame on screen before the next step
        // is queued, as in production; without them all three land in one pass.
        UpdateCheckerTestAccess::set_status_hold_ms(checker, 30, 30);
        std::atomic<int> status_at_restart{-1};
        std::atomic<bool> restarted{false};
        UpdateCheckerTestAccess::set_restart_action(checker, [&] {
            status_at_restart.store(lv_subject_get_int(checker.download_status_subject()));
            restarted.store(true);
        });
        // What the screen shows, in order.
        std::vector<int> seen;
        lv_subject_add_observer(
            checker.download_status_subject(),
            [](lv_observer_t* observer, lv_subject_t* subject) {
                auto* seen = static_cast<std::vector<int>*>(lv_observer_get_user_data(observer));
                seen->push_back(lv_subject_get_int(subject));
            },
            &seen);
        const auto worker = UpdateCheckerTestAccess::make_download_worker(checker);
        // The download worker's half: the install, on a worker with a token
        // of this run, exactly as production reaches do_install().
        std::thread installer(
            [&] { UpdateCheckerTestAccess::do_install_as(checker, worker, tarball); });
        // The main thread's half: the queue that carries each report and
        // then the restart.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!restarted.load() && std::chrono::steady_clock::now() < deadline) {
            helix::ui::UpdateQueue::instance().drain();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        installer.join();

        const auto shown = [&](UpdateChecker::DownloadStatus status) {
            return std::find(seen.begin(), seen.end(), static_cast<int>(status)) != seen.end();
        };
        // Zero is a pass; each set bit names what was missing.
        int missing = 0;
        if (!restarted.load())
            missing |= 1;
        if (!shown(UpdateChecker::DownloadStatus::Installing))
            missing |= 2;
        if (status_at_restart.load() != static_cast<int>(UpdateChecker::DownloadStatus::Restarting))
            missing |= 4;
        if (!shown(UpdateChecker::DownloadStatus::Complete))
            missing |= 8;
        std::remove(helix::app_constants::update::update_restart_marker_path().c_str());
        _exit(missing);
    }
    REQUIRE(pid > 0);
    int wstatus = 0;
    for (int i = 0; i < 3000 && waitpid(pid, &wstatus, WNOHANG) == 0; ++i)
        usleep(10 * 1000);
    if (waitpid(pid, &wstatus, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &wstatus, 0);
        FAIL("do_install did not return within 30s");
    }
    INFO("child exit " << WEXITSTATUS(wstatus)
                       << " (bits: 1 no restart, 2 Installing never shown, 4 not Restarting at the "
                          "restart, 8 Complete never shown)");
    CHECK((WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0));

    remove_dir(tmp);
}

TEST_CASE("A download worker starts with the install settings of the checker and a live state",
          "[update_checker][download]") {
    auto& checker = UpdateChecker::instance();
    checker.init();
    UpdateCheckerTestAccess::seed_available_update(checker, "9.9.9",
                                                   "https://invalid.test/plan.zip");
    // A setting of the checker's own, so the plan is seen to carry it and not
    // a constant. Back to the default when this ends, however it ends.
    UpdateCheckerTestAccess::set_install_timeout(checker, 7);
    struct RestoreTimeout {
        ~RestoreTimeout() {
            UpdateCheckerTestAccess::set_install_timeout(UpdateChecker::instance(), 600);
        }
    } restore_timeout;

    const auto worker = UpdateCheckerTestAccess::make_download_worker(checker);

    REQUIRE(worker);
    // The flags do_install() sets on this worker's own copy.
    REQUIRE(worker->plan.state);
    CHECK_FALSE(worker->plan.state->installing.load());
    // The release as the main thread sees it.
    CHECK(worker->version == "9.9.9");
    CHECK(worker->url == "https://invalid.test/plan.zip");
    CHECK(worker->sha256 == std::string(64, '0'));
    CHECK(worker->download_bytes == 1024);
    // And the install plan it will run.
    CHECK(worker->plan.version == "9.9.9");
    CHECK(worker->plan.timeout_seconds == 7);
}

TEST_CASE("UpdateChecker do_install refuses a worker whose download was cancelled",
          "[update_checker][download]") {
    auto& checker = UpdateChecker::instance();
    checker.init();
    // Test mode stands in for install.sh: an install that starts reports the
    // error below, and one that is refused reports Idle.
    ScopedRuntimeConfig scoped_config;
    get_runtime_config()->test_mode = true;
    const std::string tarball = "/nonexistent/helix-cancelled-install.tar.gz";

    UpdateCheckerTestAccess::arm_tail_worker(checker, [](const auto&) {});
    const auto live = UpdateCheckerTestAccess::live_worker(checker);
    REQUIRE(live);
    REQUIRE(
        wait_until_true([&] { return !checker.download_in_flight(); }, std::chrono::seconds(5)));
    UpdateCheckerTestAccess::do_install_as(checker, live, tarball);
    // A worker's report is two hops on the queue: the worker's, then the
    // subject update it defers. One pass leaves the second hop queued.
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(checker.get_download_status() == UpdateChecker::DownloadStatus::Error);
    REQUIRE(checker.get_download_error() == "Test mode never runs the installer");

    // The same call for a worker the user cancelled leaves the install unstarted.
    UpdateCheckerTestAccess::arm_tail_worker(checker, [](const auto&) {});
    const auto cancelled = UpdateCheckerTestAccess::live_worker(checker);
    REQUIRE(cancelled);
    REQUIRE(
        wait_until_true([&] { return !checker.download_in_flight(); }, std::chrono::seconds(5)));
    checker.cancel_download();
    UpdateCheckerTestAccess::do_install_as(checker, cancelled, tarball);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(checker.get_download_status() == UpdateChecker::DownloadStatus::Idle);
    CHECK(checker.get_download_error().empty());
}

TEST_CASE("UpdateChecker a main-thread call from a stale download worker is dropped",
          "[update_checker][download]") {
    auto& checker = UpdateChecker::instance();
    checker.init();

    // The install queues two calls for the main thread through the worker. One
    // from a worker that outlived shutdown() must not run against the next
    // session, so it takes the same token as a status report.
    UpdateCheckerTestAccess::arm_tail_worker(checker, [](const auto&) {});
    const auto stale = UpdateCheckerTestAccess::live_worker(checker);
    REQUIRE(stale);
    REQUIRE(
        wait_until_true([&] { return !checker.download_in_flight(); }, std::chrono::seconds(5)));
    checker.shutdown();
    checker.init();

    bool ran = false;
    UpdateCheckerTestAccess::queue_as_worker(*stale, "test::stale_worker_call",
                                             [&ran]() { ran = true; });
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(ran);

    // The same call from the session's own worker runs.
    UpdateCheckerTestAccess::arm_tail_worker(checker, [](const auto&) {});
    const auto live = UpdateCheckerTestAccess::live_worker(checker);
    REQUIRE(live);
    REQUIRE(
        wait_until_true([&] { return !checker.download_in_flight(); }, std::chrono::seconds(5)));
    UpdateCheckerTestAccess::queue_as_worker(*live, "test::live_worker_call",
                                             [&ran]() { ran = true; });
    CHECK_FALSE(ran);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(ran);
}

TEST_CASE_METHOD(GlobalPrintStateFixture,
                 "UpdateChecker a report queued by a stale download worker is dropped",
                 "[update_checker][download][shutdown]") {
    auto& checker = UpdateChecker::instance();
    checker.init();

    // A worker that started before shutdown() carries that run's generation.
    UpdateCheckerTestAccess::arm_tail_worker(checker, [](const auto&) {});
    const auto stale = UpdateCheckerTestAccess::live_worker(checker);
    REQUIRE(stale);
    REQUIRE(
        wait_until_true([&] { return !checker.download_in_flight(); }, std::chrono::seconds(5)));
    checker.shutdown();
    // A later init() does not bring that generation back.
    checker.init();

    UpdateCheckerTestAccess::report_as_worker(checker, *stale,
                                              UpdateChecker::DownloadStatus::Error);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(checker.get_download_status() == UpdateChecker::DownloadStatus::Idle);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "UpdateChecker paints the terminal status before the restart runs",
                 "[update_checker][download][restart][slow]") {
    auto& checker = UpdateChecker::instance();
    checker.init();
    UpdateCheckerTestAccess::reset_restart_state(checker);
    UpdateCheckerTestAccess::set_status_hold_ms(checker, 60, 60);

    std::atomic<int> status_when_restarted{-1};
    std::atomic<bool> restarted{false};
    UpdateCheckerTestAccess::set_restart_action(checker, [&] {
        status_when_restarted.store(lv_subject_get_int(checker.download_status_subject()));
        restarted.store(true);
    });

    checker.report_download_status(UpdateChecker::DownloadStatus::Installing, 100, "");
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(lv_subject_get_int(checker.download_status_subject()) ==
            static_cast<int>(UpdateChecker::DownloadStatus::Installing));

    // The download worker's half: install.sh has returned 0, publish the
    // terminal frames and hand the restart over.
    std::thread worker([&] {
        // FIXED_TMP_OK: read-only input: the restart is a stand-in, nothing opens the directory
        UpdateCheckerTestAccess::finish_install_and_restart(checker, "/tmp/helix-test-install-root",
                                                            "9.9.9");
    });

    // The LVGL thread's half: keep draining so the deferred subject writes
    // actually land, and record what the screen would have shown.
    std::vector<int> seen;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (!restarted.load() && std::chrono::steady_clock::now() < deadline) {
        helix::ui::UpdateQueue::instance().drain();
        seen.push_back(lv_subject_get_int(checker.download_status_subject()));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    helix::ui::UpdateQueue::instance().drain();
    worker.join();

    REQUIRE(restarted.load());

    // ::_exit(0) used to fire from the download worker while the Complete write
    // was still sitting in the UpdateQueue, so the last frame the user ever saw
    // was "Installing... Do not power off your printer."
    CHECK(status_when_restarted.load() ==
          static_cast<int>(UpdateChecker::DownloadStatus::Restarting));

    // Restarting (7) is rendered by update_download_modal.xml and was reachable
    // from nothing in C++ — the modal's own comment described a transition that
    // did not exist.
    CHECK(std::find(seen.begin(), seen.end(),
                    static_cast<int>(UpdateChecker::DownloadStatus::Restarting)) != seen.end());
    CHECK(std::find(seen.begin(), seen.end(),
                    static_cast<int>(UpdateChecker::DownloadStatus::Complete)) != seen.end());

    UpdateCheckerTestAccess::set_restart_action(checker, nullptr);
    UpdateCheckerTestAccess::reset_restart_state(checker);
    checker.report_download_status(UpdateChecker::DownloadStatus::Idle, 0, "");
    helix::ui::UpdateQueue::instance().drain();
    checker.shutdown();
}

// ============================================================================
// moonraker.conf channel sync
// ============================================================================

#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_config_manager.h"

namespace {

/// Counts config reads and writes; the mock's injected config root records their content.
class CountingTransfers : public MoonrakerFileTransferAPIMock {
  public:
    using MoonrakerFileTransferAPIMock::MoonrakerFileTransferAPIMock;
    int uploads = 0;
    int downloads = 0;
    /// Runs after each download has delivered its result.
    helix::SharedCallback<void()> after_download;
    void download_file(const std::string& root, const std::string& path, StringCallback on_success,
                       ErrorCallback on_error) override {
        ++downloads;
        MoonrakerFileTransferAPIMock::download_file(root, path, std::move(on_success),
                                                    std::move(on_error));
        if (after_download)
            after_download();
    }
    void upload_file(const std::string& root, const std::string& path, const std::string& content,
                     SuccessCallback on_success, ErrorCallback on_error) override {
        ++uploads;
        MoonrakerFileTransferAPIMock::upload_file(root, path, content, std::move(on_success),
                                                  std::move(on_error));
    }
};

class ChannelSyncApi : public MoonrakerAPIMock {
  public:
    ChannelSyncApi(helix::MoonrakerClient& client, helix::PrinterState& state)
        : MoonrakerAPIMock(client, state), xfers_(client, "http://127.0.0.1:1") {}
    MoonrakerFileTransferAPI& transfers() override {
        return xfers_;
    }
    void restart_moonraker(SuccessCallback on_success, ErrorCallback) override {
        ++restarts;
        if (on_restart)
            on_restart();
        if (on_success)
            on_success();
    }
    CountingTransfers xfers_;
    int restarts = 0;
    /// Moonraker re-reading its config: the fixture reloads the loaded entries.
    std::function<void()> on_restart;
};

const char* const kConf = "[server]\nhost: 0.0.0.0\n\n"
                          "[update_manager helixscreen]\ntype: web\nchannel: {}\n"
                          "repo: prestonbrown/helixscreen\npath: {}\n";

constexpr const char* kInstallRoot = "/opt/helixscreen";

struct ChannelSyncFixture : public GlobalPrintStateFixture {
    MoonrakerClientMock client;
    helix::PrinterState state;
    ChannelSyncApi api{client, state};

    bool checks_were_blocked = false;

    ChannelSyncFixture() {
        api.on_restart = [this] { load_entries(); };
        // A printer of its own: nothing restarted or logged for an earlier one.
        UpdateChecker::instance().detach(client);
        get_printer_state().init_subjects(false);
        api.set_http_base_url("http://127.0.0.1:7125");
        set_moonraker_api(&api);
        auto& checker = UpdateChecker::instance();
        checks_were_blocked = UpdateCheckerTestAccess::checks_blocked(checker);
        UpdateCheckerTestAccess::set_checks_blocked(checker, true);
        // The build under test is a prerelease; these cases run as a stable one.
        saved_running_version = UpdateCheckerTestAccess::running_version(checker);
        UpdateCheckerTestAccess::set_running_version(checker, "1.1.0");
        // Whatever this host's environment says, the app manages its own updates here.
        UpdateCheckerTestAccess::set_externally_managed_probe(checker, [] { return false; });
    }

    std::string install_root = kInstallRoot;
    std::string saved_running_version;
    ~ChannelSyncFixture() override {
        UpdateCheckerTestAccess::set_externally_managed_probe(UpdateChecker::instance(), nullptr);
        UpdateCheckerTestAccess::set_running_version(UpdateChecker::instance(),
                                                     saved_running_version);
        UpdateCheckerTestAccess::set_checks_blocked(UpdateChecker::instance(), checks_were_blocked);
        set_moonraker_api(nullptr);
    }

    void seed(const std::string& conf) {
        seed_files({{"moonraker.conf", conf}});
    }
    void seed_files(const std::map<std::string, std::string>& files) {
        api.xfers_.set_config_files(files);
        api.files_mock().set_config_files(files);
        seeded_names.clear();
        for (const auto& [name, text] : files)
            seeded_names.push_back(name);
        load_entries();
    }
    /// What Moonraker loads from the files as they are now: the stanza, if any is
    /// listed, with its channel.
    void load_entries() {
        std::map<std::string, std::string> current;
        for (const auto& name : seeded_names)
            current[name] = api.xfers_.get_uploaded_config(name).value_or("");
        std::map<std::string, std::string> entries;
        const std::string file = helix::MoonrakerConfigManager::find_section_file(
            current, "moonraker.conf", "update_manager helixscreen");
        if (!file.empty())
            entries["helixscreen"] = helix::MoonrakerConfigManager::get_section_value(
                current[file], "update_manager helixscreen", "channel");
        client.set_update_manager_entries(entries);
    }
    std::vector<std::string> seeded_names;
    void set_app_channel(int channel) {
        Config::get_instance()->set<int>("/update/channel", channel);
    }
    void start_sync() {
        UpdateCheckerTestAccess::sync_moonraker_channel_for(UpdateChecker::instance(),
                                                            install_root);
    }
    std::string sync() {
        start_sync();
        return drain();
    }
    std::string drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        return api.xfers_.get_uploaded_config("moonraker.conf").value_or("");
    }
    static std::string conf(const char* channel, const char* path = kInstallRoot) {
        return fmt::format(kConf, channel, path);
    }
    /// conf() as the installer leaves it on beta or dev: switched off.
    static std::string off(const char* channel, const char* path = kInstallRoot) {
        return helix::MoonrakerConfigManager::switch_section_off(conf(channel, path),
                                                                 "update_manager helixscreen");
    }
};

} // namespace

/// tests/fixtures/moonraker_stanza/<name>: the installer's stanza, on and off,
/// shared with tests/shell/test_moonraker_config.bats.
std::string stanza_fixture(const std::string& name) {
    std::string src = __FILE__;
    const auto pos = src.rfind("/tests/unit/");
    const std::string dir = pos == std::string::npos ? "tests/" : src.substr(0, pos) + "/tests/";
    std::ifstream in(dir + "fixtures/moonraker_stanza/" + name);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

TEST_CASE("The stanza switches off and on exactly as the installer does",
          "[update_checker][moonraker_channel][2147]") {
    using helix::MoonrakerConfigManager;
    const std::string on = stanza_fixture("on.conf");
    const std::string off_text = stanza_fixture("off.conf");
    REQUIRE(on.find("[update_manager helixscreen]") != std::string::npos);
    REQUIRE(off_text.find("#~ [update_manager helixscreen]") != std::string::npos);

    CHECK(MoonrakerConfigManager::switch_section_off(on, "update_manager helixscreen") == off_text);
    CHECK(MoonrakerConfigManager::switch_section_on(off_text, "update_manager helixscreen") == on);
    CHECK(MoonrakerConfigManager::has_switched_off_section(off_text, "update_manager helixscreen"));
    CHECK_FALSE(MoonrakerConfigManager::has_switched_off_section(on, "update_manager helixscreen"));
    // Nothing to switch: the bytes come back as they were.
    CHECK(MoonrakerConfigManager::switch_section_off(off_text, "update_manager helixscreen") ==
          off_text);
    CHECK(MoonrakerConfigManager::switch_section_on(on, "update_manager helixscreen") == on);
}

TEST_CASE("effective_channel answers the installer's channel table",
          "[update_checker][moonraker_channel][2147]") {
    // tests/fixtures/update_channel_mapping.tsv is read by test_r2_installer.bats too.
    std::string src = __FILE__;
    const auto pos = src.rfind("/tests/unit/");
    const std::string dir = pos == std::string::npos ? "tests/" : src.substr(0, pos) + "/tests/";
    std::ifstream in(dir + "fixtures/update_channel_mapping.tsv");
    REQUIRE(in.is_open());
    int rows = 0;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream fields(line);
        int stored = 0;
        std::string want;
        fields >> stored >> want;
        INFO(line);
        CHECK(std::string(UpdateChecker::channel_name(UpdateChecker::effective_channel(stored))) ==
              want);
        ++rows;
    }
    CHECK(rows >= 5);
}

TEST_CASE("Only the installer's exact switched-off block is ever switched on",
          "[update_checker][moonraker_channel][2147]") {
    using helix::MoonrakerConfigManager;
    const char* section = "update_manager helixscreen";
    const std::string user_lines = GENERATE(
        // A user's own commented-out copy, without the end line.
        std::string("#~ [update_manager helixscreen]\n#~ type: web\n#~ channel: beta\n"),
        // Plain comments, and a "#~" without the space.
        std::string("# [update_manager helixscreen]\n# channel: beta\n"),
        std::string("#~[update_manager helixscreen]\n#~channel: beta\n"
                    "#~ # end [update_manager helixscreen]\n"),
        // The header with something after it.
        std::string("#~ [update_manager helixscreen] old\n#~ type: web\n"
                    "#~ # end [update_manager helixscreen]\n"),
        // A line without the exact prefix inside the block.
        std::string("#~ [update_manager helixscreen]\n# type: web\n"
                    "#~ # end [update_manager helixscreen]\n"),
        // Another section opening before the end line.
        std::string("#~ [update_manager helixscreen]\n#~ [update_manager other]\n"
                    "#~ # end [update_manager helixscreen]\n"));
    const std::string content = "[server]\nhost: 0.0.0.0\n\n" + user_lines;

    CHECK(MoonrakerConfigManager::switch_section_on(content, section) == content);
    CHECK_FALSE(MoonrakerConfigManager::has_switched_off_section(content, section));
}

TEST_CASE("A settings.json still holding /update/moonraker_channel loads as before",
          "[update_checker][moonraker_channel][2147]") {
    namespace fs = std::filesystem;
    const fs::path dir =
        fs::temp_directory_path() / ("helix-old-mr-channel-" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const char* prev_env = std::getenv("HELIX_CONFIG_DIR");
    const bool had_dir = prev_env != nullptr;
    const std::string saved_dir = had_dir ? prev_env : "";
    setenv("HELIX_CONFIG_DIR", dir.c_str(), 1);
    const std::string path = (dir / "settings.json").string();
    {
        std::ofstream f(path);
        f << json{{"config_version", helix::kCurrentConfigVersion},
                  {"update", {{"channel", 1}, {"moonraker_channel", "beta"}}},
                  {"wizard_completed", true}}
                 .dump(2);
    }

    {
        Config config;
        config.init(path);
        CHECK(config.get<int>("/update/channel", -1) == 1);
        CHECK(config.get<bool>("/wizard_completed", false));
        config.clear_path();
    }

    if (had_dir)
        setenv("HELIX_CONFIG_DIR", saved_dir.c_str(), 1);
    else
        unsetenv("HELIX_CONFIG_DIR");
    fs::remove_all(dir);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync ignores a leftover /update/moonraker_channel",
                 "[update_checker][moonraker_channel][2147]") {
    Config::get_instance()->set<std::string>("/update/moonraker_channel", "beta");
    seed(conf("stable"));
    set_app_channel(0);

    CHECK(sync() == conf("stable"));
    CHECK(api.xfers_.uploads == 0);
    CHECK(UpdateChecker::instance().get_channel() == UpdateChecker::UpdateChannel::Stable);
}

TEST_CASE("Only the mod's user include is editable where a firmware mod owns moonraker.conf",
          "[update_checker][moonraker_channel][2147]") {
    CHECK(UpdateChecker::stanza_file_editable("mod_data/user.moonraker.conf", true));
    CHECK(UpdateChecker::stanza_file_editable("user.moonraker.conf", true));
    CHECK_FALSE(UpdateChecker::stanza_file_editable("moonraker.conf", true));
    CHECK_FALSE(UpdateChecker::stanza_file_editable("mod/moonraker.conf", true));
    CHECK(UpdateChecker::stanza_file_editable("moonraker.conf", false));
    CHECK(UpdateChecker::stanza_file_editable("mainsail.conf", false));
}

TEST_CASE_METHOD(ChannelSyncFixture,
                 "Channel sync switches the stanza back on with the installer's text",
                 "[update_checker][moonraker_channel][2147]") {
    seed(stanza_fixture("off.conf")); // its path: is kInstallRoot
    set_app_channel(0);               // Stable

    CHECK(sync() == stanza_fixture("on.conf"));
    CHECK(api.xfers_.uploads == 1);
    CHECK(api.restarts == 1);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync switches a listed stanza off on beta and dev",
                 "[update_checker][moonraker_channel][2147]") {
    SECTION("beta") {
        seed(conf("stable"));
        set_app_channel(1);
    }
    SECTION("dev, with beta features off") {
        seed(conf("stable"));
        Config::get_instance()->set<bool>("/beta_features", false);
        set_app_channel(2);
    }
    SECTION("a stanza still naming beta is switched off naming stable") {
        seed(conf("beta"));
        set_app_channel(1);
    }
    CHECK(sync() == off("stable"));
    CHECK(api.xfers_.uploads == 1);
    CHECK(api.restarts == 1);
}

TEST_CASE_METHOD(ChannelSyncFixture,
                 "Channel sync keeps the stanza off while a prerelease runs on stable",
                 "[update_checker][moonraker_channel][2147]") {
    // Moonraker would offer the newest stable release, older than this build.
    UpdateCheckerTestAccess::set_running_version(UpdateChecker::instance(), "1.1.0-rc.5");
    set_app_channel(0); // Stable
    SECTION("a listed stanza is switched off") {
        seed(conf("stable"));
        CHECK(sync() == off("stable"));
    }
    SECTION("a switched-off stanza stays off") {
        seed(off("stable"));
        CHECK(sync() == off("stable"));
        CHECK(api.restarts == 0);
    }
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync holds a listed stanza to the stable channel",
                 "[update_checker][moonraker_channel][2147]") {
    set_app_channel(0);
    seed(conf("beta"));
    CHECK(sync() == conf("stable"));
    CHECK(api.restarts == 1);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync leaves a stanza that already matches alone",
                 "[update_checker][moonraker_channel]") {
    SECTION("listed on stable") {
        seed(conf("stable"));
        set_app_channel(0);
        CHECK(sync() == conf("stable"));
    }
    SECTION("switched off on beta") {
        seed(off("stable"));
        set_app_channel(1);
        CHECK(sync() == off("stable"));
    }
    CHECK(api.xfers_.uploads == 0);
    CHECK(api.restarts == 0);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync never creates a stanza",
                 "[update_checker][moonraker_channel]") {
    const std::string bare = "[server]\nhost: 0.0.0.0\n";
    seed(bare);
    set_app_channel(0);

    CHECK(sync() == bare);
    CHECK(api.xfers_.uploads == 0);
    CHECK(api.restarts == 0);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync switches off a stanza moonraker.conf includes",
                 "[update_checker][moonraker_channel][update_channel_sync]") {
    const std::string root = "[server]\nhost: 0.0.0.0\n\n[include mainsail.conf]\n";
    seed_files({{"moonraker.conf", root}, {"mainsail.conf", conf("stable")}});
    set_app_channel(1);

    CHECK(sync() == root);
    CHECK(api.xfers_.get_uploaded_config("mainsail.conf") == off("stable"));
    CHECK(api.xfers_.uploads == 1);
    CHECK(api.restarts == 1);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync leaves another install's included stanza alone",
                 "[update_checker][moonraker_channel][update_channel_sync]") {
    const std::string root = "[include conf.d/*.conf]\n";
    seed_files(
        {{"moonraker.conf", root}, {"conf.d/helix.conf", conf("stable", "/home/pi/helixscreen")}});
    set_app_channel(1);

    CHECK(sync() == root);
    CHECK(api.xfers_.get_uploaded_config("conf.d/helix.conf") ==
          conf("stable", "/home/pi/helixscreen"));
    CHECK(api.xfers_.uploads == 0);
    CHECK(api.restarts == 0);
}

TEST_CASE_METHOD(
    ChannelSyncFixture,
    "Channel sync waits for a printing or paused job to end, then switches and restarts",
    "[update_checker][moonraker_channel][2147]") {
    seed(conf("stable"));
    set_app_channel(1);
    const char* held = GENERATE("printing", "paused");
    drive_lifecycle(get_printer_state(), held, PrintStartPhase::IDLE);
    REQUIRE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));

    // Nothing is written or restarted while the job holds the machine.
    CHECK(sync() == conf("stable"));
    CHECK(api.xfers_.uploads == 0);
    CHECK(api.restarts == 0);

    const char* ended = GENERATE("standby", "complete", "cancelled", "error");
    drive_lifecycle(get_printer_state(), ended, PrintStartPhase::IDLE);
    REQUIRE_FALSE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));
    CHECK(drain() == off("stable"));
    CHECK(api.xfers_.uploads == 1);
    CHECK(api.restarts == 1);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync matches the stanza path after canonicalizing",
                 "[update_checker][moonraker_channel]") {
    seed(conf("stable", "/opt/./helixscreen/"));
    set_app_channel(1);

    CHECK(sync() == off("stable", "/opt/./helixscreen/"));
    CHECK(api.restarts == 1);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync reads a stanza path under ~ as Moonraker does",
                 "[update_checker][moonraker_channel][update_channel_sync]") {
    helix::ScopedEnv home("HOME", "/opt");
    const char* path = "~/helixscreen";
    seed(conf("stable", path));
    set_app_channel(1);

    CHECK(sync() == off("stable", path));
    CHECK(api.restarts == 1);
}

TEST_CASE_METHOD(ChannelSyncFixture,
                 "Channel sync leaves the entry to whatever manages updates outside the app",
                 "[update_checker][moonraker_channel][update_channel_sync]") {
    UpdateCheckerTestAccess::set_externally_managed_probe(UpdateChecker::instance(),
                                                          [] { return true; });
    SECTION("listed while the app follows Beta") {
        seed(conf("stable"));
        set_app_channel(1);
        CHECK(sync() == conf("stable"));
    }
    SECTION("switched off while the app follows Stable") {
        seed(off("stable"));
        set_app_channel(0);
        CHECK(sync() == off("stable"));
    }
    CHECK(api.xfers_.uploads == 0);
    CHECK(api.restarts == 0);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync never touches another install's stanza",
                 "[update_checker][moonraker_channel]") {
    SECTION("listed, naming a different directory") {
        seed(conf("stable", "/home/pi/helixscreen"));
        set_app_channel(1);
        CHECK(sync() == conf("stable", "/home/pi/helixscreen"));
    }
    SECTION("switched off, naming a different directory") {
        seed(off("stable", "/home/pi/helixscreen"));
        set_app_channel(0);
        CHECK(sync() == off("stable", "/home/pi/helixscreen"));
    }
    SECTION("this install's directory is unknown") {
        seed(conf("stable"));
        set_app_channel(1);
        install_root.clear();
        CHECK(sync() == conf("stable"));
    }
    CHECK(api.xfers_.uploads == 0);
    CHECK(api.restarts == 0);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync never writes to a remote Moonraker",
                 "[update_checker][moonraker_channel]") {
    seed(conf("stable"));
    set_app_channel(1);
    api.set_http_base_url("http://203.0.113.7:7125"); // TEST-NET-3, never this host

    CHECK(sync() == conf("stable"));
    CHECK(api.xfers_.uploads == 0);
    CHECK(api.restarts == 0);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync abandons a printer it was detached from",
                 "[update_checker][moonraker_channel]") {
    seed(conf("stable"));
    set_app_channel(1);

    // Detached after the read, while the write waits on the queue.
    api.xfers_.after_download = [this] { UpdateChecker::instance().detach(client); };

    CHECK(sync() == conf("stable"));
    CHECK(api.xfers_.downloads == 1);
    CHECK(api.xfers_.uploads == 0);
    CHECK(api.restarts == 0);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync reads no include after a detach",
                 "[update_checker][moonraker_channel][update_channel_sync]") {
    const std::string root = "[include mainsail.conf]\n";
    seed_files({{"moonraker.conf", root}, {"mainsail.conf", conf("stable")}});
    set_app_channel(1);
    // Detached between reading moonraker.conf and the file it includes.
    api.xfers_.after_download = [this] { UpdateChecker::instance().detach(client); };

    CHECK(sync() == root);
    CHECK(api.xfers_.downloads == 1);
    CHECK(api.xfers_.get_uploaded_config("mainsail.conf") == conf("stable"));
    CHECK(api.xfers_.uploads == 0);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync writes nothing when an include cannot be read",
                 "[update_checker][moonraker_channel][update_channel_sync]") {
    // moonraker.conf defines the stanza itself; the walk still refuses a config
    // missing a file Moonraker reads, which might hold the stanza that wins.
    const std::string root = conf("stable") + "\n[include mainsail.conf]\n";
    api.files_mock().set_config_files({{"moonraker.conf", root}, {"mainsail.conf", ""}});
    api.xfers_.set_config_files({{"moonraker.conf", root}});
    set_app_channel(1);

    CHECK(sync() == root);
    CHECK(api.xfers_.uploads == 0);
    CHECK(api.restarts == 0);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync restarts no printer it was detached from",
                 "[update_checker][moonraker_channel]") {
    seed(conf("stable"));
    set_app_channel(1);
    client.defer_next("machine.update.status");

    CHECK(sync() == off("stable"));
    UpdateChecker::instance().detach(client);
    client.fire_deferred("machine.update.status");
    drain();

    CHECK(api.restarts == 0);
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync never restarts a busy update_manager",
                 "[update_checker][moonraker_channel]") {
    seed(conf("stable"));
    set_app_channel(1);

    SECTION("update_manager reports busy") {
        client.set_update_manager_busy(true);
    }
    SECTION("update_manager status unavailable") {
        client.fail_next("machine.update.status");
    }
    CHECK(sync() == off("stable"));
    CHECK(api.restarts == 0);

    // The next sync finds the file matching but Moonraker still listing it.
    client.set_update_manager_busy(false);
    CHECK(sync() == off("stable"));
    CHECK(api.xfers_.uploads == 1);
    CHECK(api.restarts == 1);
}

TEST_CASE_METHOD(ChannelSyncFixture,
                 "Channel sync restarts Moonraker when its loaded entry disagrees with a file that "
                 "already matches",
                 "[update_checker][moonraker_channel][2147]") {
    SECTION("beta, file switched off, Moonraker still listing it") {
        seed(off("stable"));
        client.set_update_manager_entries({{"helixscreen", "stable"}});
        set_app_channel(1);
    }
    SECTION("stable, file listed, Moonraker not listing it") {
        seed(conf("stable"));
        client.set_update_manager_entries({});
        set_app_channel(0);
    }
    SECTION("stable, file listed on stable, Moonraker still on beta") {
        seed(conf("stable"));
        client.set_update_manager_entries({{"helixscreen", "beta"}});
        set_app_channel(0);
    }
    start_sync();
    drain();
    CHECK(api.xfers_.uploads == 0);
    CHECK(api.restarts == 1);
}

TEST_CASE_METHOD(ChannelSyncFixture,
                 "Channel sync never restarts Moonraker for a stanza another copy decides",
                 "[update_checker][moonraker_channel][2147]") {
    // Another file Moonraker reads defines the stanza too (a firmware mod's conf, a
    // second include): switching this one off cannot unlist HelixScreen.
    const std::string root = "[update_manager helixscreen]\ntype: web\nchannel: beta\n"
                             "path: /home/pi/helixscreen\n\n[include extra.conf]\n";
    seed_files({{"moonraker.conf", root}, {"extra.conf", conf("stable")}});
    client.set_update_manager_entries({{"helixscreen", "beta"}});
    set_app_channel(1);

    for (int round = 0; round < 3; ++round) {
        start_sync();
        drain();
    }
    CHECK(api.xfers_.get_uploaded_config("extra.conf") == off("stable"));
    CHECK(api.restarts == 0);
}

TEST_CASE_METHOD(ChannelSyncFixture,
                 "Channel sync restarts Moonraker once for a file state a restart did not fix",
                 "[update_checker][moonraker_channel][2147]") {
    seed(off("stable"));
    client.set_update_manager_entries({{"helixscreen", "stable"}});
    api.on_restart = nullptr; // Moonraker comes back still listing it
    set_app_channel(1);

    for (int round = 0; round < 3; ++round) {
        start_sync();
        drain();
    }
    CHECK(api.restarts == 1);
    CHECK(api.xfers_.uploads == 0);
}

TEST_CASE_METHOD(ChannelSyncFixture,
                 "Channel sync writes nothing when a job starts during the read",
                 "[update_checker][moonraker_channel][2147]") {
    seed(conf("stable"));
    set_app_channel(1);
    bool started = false;
    api.xfers_.after_download = [this, &started] {
        if (started)
            return;
        started = true;
        drive_lifecycle(get_printer_state(), "printing", PrintStartPhase::IDLE);
    };

    CHECK(sync() == conf("stable"));
    CHECK(api.xfers_.uploads == 0);
    CHECK(api.restarts == 0);

    drive_lifecycle(get_printer_state(), "complete", PrintStartPhase::IDLE);
    CHECK(drain() == off("stable"));
    CHECK(api.xfers_.uploads == 1);
    CHECK(api.restarts == 1);
}

TEST_CASE_METHOD(ChannelSyncFixture, "The newest channel sync wins over one still in flight",
                 "[update_checker][moonraker_channel]") {
    seed(conf("stable"));
    set_app_channel(1);
    start_sync(); // downloads inline; its switch-off upload waits on the queue

    set_app_channel(0);
    start_sync(); // listed on stable already: nothing to write

    CHECK(drain() == conf("stable"));
    CHECK(api.xfers_.uploads == 0);
}

TEST_CASE_METHOD(ChannelSyncFixture,
                 "A job starting during the update status check blocks the restart",
                 "[update_checker][moonraker_channel]") {
    seed(conf("stable"));
    set_app_channel(1);
    client.defer_next("machine.update.status");

    CHECK(sync() == off("stable"));
    drive_lifecycle(get_printer_state(), "printing", PrintStartPhase::IDLE);
    REQUIRE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));
    client.fire_deferred("machine.update.status");
    drain();
    CHECK(api.restarts == 0);

    // The restart is owed, and made once the job ends; the file is not written again.
    drive_lifecycle(get_printer_state(), "complete", PrintStartPhase::IDLE);
    drain();
    CHECK(api.restarts == 1);
    CHECK(api.xfers_.uploads == 1);
}

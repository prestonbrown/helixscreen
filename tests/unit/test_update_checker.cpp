// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../fake_moonraker_client.h"
#include "../helix_test_fixture.h"
#include "../test_helpers/armed_timers.h"
#include "../test_helpers/fresh_process.h"
#include "../test_helpers/live_thread_count.h"
#include "../test_helpers/sanitizer_build.h"
#include "../test_helpers/scoped_board.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/scoped_update_urls.h"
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
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::version;
using json = nlohmann::json;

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
    // Written for a restart, with no installer pid: none is running.
    CHECK_FALSE(UpdateChecker::sentinel_installer_running());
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
        CHECK_FALSE(UpdateChecker::sentinel_installer_running()); // the named pid is gone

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

TEST_CASE("Startup relinks the user config only on a deployed layout without a restarting service",
          "[update_checker][external_update][2147]") {
    namespace fs = std::filesystem;
    const fs::path root =
        fs::temp_directory_path() / ("helix-startup-restore-" + std::to_string(getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "bin");
    const std::string deployed = root.string();

    SECTION("a dev tree, with no binary under <root>/bin, is never relinked") {
        CHECK_FALSE(UpdateChecker::startup_runs_restore(nullptr, deployed, true));
        CHECK_FALSE(UpdateChecker::startup_runs_restore(nullptr, "", true));
    }

    SECTION("a deployed layout") {
        { std::ofstream bin(root / "bin" / "helix-screen"); }
        // helixscreen.service sets HELIX_SERVICE_RESTARTS and runs the restore
        // itself before every start.
        CHECK_FALSE(UpdateChecker::startup_runs_restore("1", deployed, true));
        // SysV, procd and an unsupervised run: the watchdog starts the new binary
        // directly, so the app runs it.
        CHECK(UpdateChecker::startup_runs_restore(nullptr, deployed, true));
        CHECK(UpdateChecker::startup_runs_restore("", deployed, true));
        // A copy beside the printer's install never links its config to the
        // installed app's files.
        CHECK_FALSE(UpdateChecker::startup_runs_restore(nullptr, deployed, false));
    }

    SECTION("a directory named bin/helix-screen is not a deployed binary") {
        fs::create_directories(root / "bin" / "helix-screen");
        CHECK_FALSE(UpdateChecker::startup_runs_restore(nullptr, deployed, true));
    }

    fs::remove_all(root);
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

    SECTION("a script that outlives the deadline is ended, with what it started") {
        const fs::path pidfile = root / "child.pid";
        {
            std::ofstream out(script);
            out << "sleep 30 &\necho $! > '" << pidfile.string() << "'\nwait\n";
        }
        const auto start = std::chrono::steady_clock::now();
        CHECK(UpdateChecker::run_restore_user_config(root.string(),
                                                     std::chrono::milliseconds(300)) == -1);
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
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

TEST_CASE("GitHub release JSON parsing", "[update_checker][json]") {
    const std::string tarball = platform_tarball("2.0.0");
    const std::string zip = "helixscreen-" + helix::platform::current_key() + ".zip";
    const std::string tar_url = "https://x/" + tarball;
    const std::string zip_url = "https://x/" + zip;
    const auto with_assets = [](const std::string& assets) {
        return R"({"tag_name": "v2.0.0", "assets": [)" + assets + "]}";
    };
    struct Row {
        const char* name;
        std::string body;
        bool ok;
        const char* tag;
        const char* version;
        std::string url;
        size_t bytes;
        const char* notes;
        const char* published;
    };
    const Row rows[] = {
        {"a full release",
         R"({"tag_name": "v2.0.0", "body": "## What's New\n- Feature A",
             "published_at": "2025-01-15T10:00:00Z", "assets": [)" +
             asset_json(tarball) + "]}",
         true, "v2.0.0", "2.0.0", tar_url, 123, "## What's New\n- Feature A",
         "2025-01-15T10:00:00Z"},
        // A release can carry a tarball and a zip per platform beside other assets.
        {"zip wins, listed after the tarball",
         with_assets(asset_json("source.zip") + "," + asset_json(tarball) + "," + asset_json(zip)),
         true, "v2.0.0", "2.0.0", zip_url, 123, "", ""},
        {"zip wins, listed before the tarball",
         with_assets(asset_json(zip) + "," + asset_json(tarball) + "," + asset_json("debug.log")),
         true, "v2.0.0", "2.0.0", zip_url, 123, "", ""},
        {"tag only", R"({"tag_name": "v3.0.0"})", true, "v3.0.0", "3.0.0", "", 0, "", ""},
        {"no v prefix", R"({"tag_name": "1.5.0"})", true, "1.5.0", "1.5.0", "", 0, "", ""},
        {"empty assets", with_assets(""), true, "v2.0.0", "2.0.0", "", 0, "", ""},
        {"null body", R"({"tag_name": "v1.0.0", "body": null})", true, "v1.0.0", "1.0.0", "", 0, "",
         ""},
        // A field of the wrong type reads as absent; nothing here may throw.
        {"tar.gz url is a number",
         with_assets(R"({"name": ")" + tarball + R"(", "browser_download_url": 42, "size": 1})"),
         true, "v2.0.0", "2.0.0", "", 0, "", ""},
        {"tar.gz size is a numeric string",
         with_assets(R"({"name": ")" + tarball + R"(", "browser_download_url": ")" + tar_url +
                     R"(", "size": "1024"})"),
         true, "v2.0.0", "2.0.0", tar_url, 1024, "", ""},
        {"name is a number, zip size is not one",
         with_assets(R"({"name": 404, "browser_download_url": "https://x/no", "size": 10},
                        {"name": ")" +
                     zip + R"(", "browser_download_url": ")" + zip_url + R"(", "size": "big"})"),
         true, "v2.0.0", "2.0.0", zip_url, 0, "", ""},
        {"malformed JSON", R"({"tag_name": "v1.0.0" "body": "x"})", false, "", "", "", 0, "", ""},
        {"empty object", "{}", false, "", "", "", 0, "", ""},
        {"tag is not a version", R"({"tag_name": "not-a-version"})", false, "", "", "", 0, "", ""},
        {"tag is not a string", R"({"tag_name": {"nested": "object"}})", false, "", "", "", 0, "",
         ""},
        {"empty string", "", false, "", "", "", 0, "", ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        UpdateChecker::ReleaseInfo release;
        std::string error;
        REQUIRE(helix::parse_github_release(row.body, release, error) == row.ok);
        if (!row.ok) {
            CHECK_FALSE(error.empty());
            continue;
        }
        CHECK(release.tag_name == row.tag);
        CHECK(release.version == row.version);
        CHECK(release.download_url == row.url);
        CHECK(release.download_bytes == row.bytes);
        CHECK(release.release_notes == row.notes);
        CHECK(release.published_at == row.published);
    }
}

// Release Asset Keys (prestonbrown/helixscreen#1789)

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
    CHECK(release_asset_keys("armv7", Board::FlsunV400) == Keys{"armv7", "cc1"});
    // The zip an install came from: the board's package for armv7, none for a board
    // without one, and the key itself for every other build.
    using helix::platform::package_asset_key;
    CHECK(package_asset_key("armv7", Board::Ad5m) == "ad5m");
    CHECK(package_asset_key("armv7", Board::Cc1) == "cc1");
    CHECK(package_asset_key("armv7", Board::FlsunV400) == "cc1");
    CHECK(package_asset_key("armv7", Board::Generic).empty());
    CHECK(package_asset_key("armv7", Board::K1).empty());
    CHECK(package_asset_key("mips", Board::K1) == "mips");
    CHECK(package_asset_key("ad5m", Board::Ad5m) == "ad5m");
    // A dedicated build of a board whose legacy asset is its own key is not listed twice.
    CHECK(release_asset_keys("k1", Board::K1) == Keys{"k1"});
    CHECK(release_asset_keys("pi", Board::Generic) == Keys{"pi"});
}

TEST_CASE("The store apps have no release asset and are never refused for lacking one",
          "[update_checker][platform][android][ios]") {
    using helix::board::Board;
    using helix::platform::release_asset_keys;

    for (const char* app : {"android", "ios"}) {
        INFO("app key: " << app);
        CHECK_FALSE(helix::platform::installs_from_release_asset(app));
        CHECK(release_asset_keys(app, Board::Generic).empty());
        REQUIRE(helix::platform::find(app) != nullptr);
    }
    CHECK(helix::platform::installs_from_release_asset("pi"));
    CHECK(helix::platform::display_name("android") == "Android");
    CHECK(helix::platform::display_name("ios") == "iOS");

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

TEST_CASE("Both release parsers take the first asset key the release carries",
          "[update_checker][json][1789]") {
    // A release cut before the unified MIPS build: per-board entries only.
    const std::string manifest = R"({"version": "1.0.4", "tag": "v1.0.4", "assets": {
        "ad5x": {"url": "https://r/ad5x.tar.gz", "sha256": "aa", "size": 1},
        "k1":   {"url": "https://r/k1.tar.gz",   "sha256": "kk", "size": 2},
        "pi":   {"url": "https://r/pi.tar.gz",   "sha256": "pp", "size": 3}}})";
    const std::string github = R"({"tag_name": "v1.0.4", "assets": [)" +
                               asset_json("helixscreen-ad5x-v1.0.4.tar.gz") + "," +
                               asset_json("helixscreen-k1-v1.0.4.tar.gz") + R"(]})";
    const std::string unified_manifest = R"({"version": "1.0.4", "assets": {
        "k1":   {"url": "https://r/k1.tar", "sha256": "kk"},
        "mips": {"url": "https://r/mips.tar", "sha256": "mm",
                 "zip_url": "https://r/mips.zip", "zip_sha256": "mz"}}})";
    const std::string unified_github = R"({"tag_name": "v1.0.4", "assets": [)" +
                                       asset_json("helixscreen-k1-v1.0.4.tar.gz") + "," +
                                       asset_json("helixscreen-mips.zip") + R"(]})";
    struct Row {
        const char* name;
        std::vector<std::string> keys;
        std::string manifest;
        const char* manifest_url;
        const char* sha256;
        std::string github;
        const char* github_url;
    };
    const Row rows[] = {
        {"MIPS on a K1",
         {"mips", "k1"},
         manifest,
         "https://r/k1.tar.gz",
         "kk",
         github,
         "https://x/helixscreen-k1-v1.0.4.tar.gz"},
        {"MIPS on an AD5X",
         {"mips", "ad5x"},
         manifest,
         "https://r/ad5x.tar.gz",
         "aa",
         github,
         "https://x/helixscreen-ad5x-v1.0.4.tar.gz"},
        {"the unified key's zip beats an alias",
         {"mips", "k1"},
         unified_manifest,
         "https://r/mips.zip",
         "mz",
         unified_github,
         "https://x/helixscreen-mips.zip"},
        {"no listed key", {"mips"}, manifest, "", "", github, ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        UpdateChecker::ReleaseInfo from_manifest;
        UpdateChecker::ReleaseInfo from_github;
        std::string error;
        REQUIRE(helix::parse_release_manifest(row.manifest, from_manifest, error, row.keys));
        REQUIRE(helix::parse_github_release(row.github, from_github, error, row.keys));
        CHECK(from_manifest.version == "1.0.4");
        CHECK(from_manifest.download_url == row.manifest_url);
        CHECK(from_manifest.sha256 == row.sha256);
        CHECK(from_github.version == "1.0.4");
        CHECK(from_github.download_url == row.github_url);
    }

    UpdateChecker::ReleaseInfo release;
    std::string error;
    CHECK_FALSE(helix::parse_release_manifest(R"({"assets": {"k1": {"url": "u"}}})", release, error,
                                              {"k1"}));
    CHECK(error.find("version") != std::string::npos);

    // A zip_size that is not a number is no size: unknown, never a throw.
    REQUIRE(helix::parse_release_manifest(
        R"({"version": "1.0.5", "assets": {
            "k1": {"zip_url": "https://r/k1.zip", "zip_sha256": "kk", "zip_size": "big"}}})",
        release, error, {"k1"}));
    CHECK(release.download_url == "https://r/k1.zip");
    CHECK(release.download_bytes == 0);
}

TEST_CASE("Version prefix stripping", "[update_checker][version]") {
    const std::pair<const char*, const char*> rows[] = {
        {"v1.2.3", "1.2.3"}, {"V1.2.3", "1.2.3"}, {"1.2.3", "1.2.3"}, {"", ""}, {"v", ""}};
    for (const auto& [in, out] : rows) {
        INFO(in);
        CHECK(helix::strip_version_prefix(in) == out);
    }
}

#include "app_globals.h"
#include "core/update_queue.h"
#include "platform_info.h"
#include "platform_table.h"
#include "print_lifecycle_state.h"
#include "printer_state.h"
#include "system/update_checker.h"

using namespace helix;
// [slow]: it reads a process-wide thread count, so other cases must not share its
// process. It bounds the settled count from above: a joined libhv loop can stay
// listed until the kernel reaps it (prestonbrown/helixscreen#1212).
TEST_CASE("UpdateChecker callback is optional", "[update_checker][callback][slow]") {
    // No real network: the dev channel reads its endpoint from update_urls.json and
    // is exempt from the rate limiter, so a closed loopback port drives the whole
    // check cycle to a fast refusal.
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

TEST_CASE("The download directory comes from the environment the download was planned with",
          "[update_checker]") {
    helix::ScopedEnv planned_tmpdir("TMPDIR", "/helix-planned-tmpdir");
    const auto planned = helix::ChildEnvironment::snapshot();
    // The main thread changes the environment after the plan was made.
    helix::ScopedEnv changed_tmpdir("TMPDIR", "/helix-changed-later");

    const auto candidates = UpdateChecker::download_dir_candidates(planned);
    const auto has = [&](const char* dir) {
        return std::find(candidates.begin(), candidates.end(), dir) != candidates.end();
    };
    CHECK(has("/helix-planned-tmpdir"));
    CHECK_FALSE(has("/helix-changed-later"));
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

TEST_CASE("UpdateChecker install_failure_detail names the cause, not the step",
          "[update_checker][install_failure_detail]") {
    // The installer's step line ("[n/N] <title> ... FAILED") follows the lines
    // that say why; the touchscreen needs the why.
    struct Row {
        const char* name;
        std::vector<std::string> lines;
        const char* shown;
    };
    const Row rows[] = {
        {"an [ERROR] line wins over a later FAILED step line",
         {"[3/6] Downloaded ... ok (40 MB)",
          "      \033[0;31m[ERROR]\033[0m Not enough space on /opt (12MB free)",
          "[4/6] Installed files ... FAILED", "Nothing on your printer was changed."},
         "[ERROR] Not enough space on /opt (12MB free)"},
        {"a refusal block names its cause first, not the how-to-fix tail",
         {"[ERROR] Cannot write the service definition to /etc/init.d.",
          "[ERROR] Filesystem: overlayfs:/overlay (0MB free) -- full or read-only.", "[ERROR] ",
          "[ERROR] Deleting print files or gcode will NOT help.",
          "[ERROR] Free a few MB there, then re-run this installer."},
         "[ERROR] Cannot write the service definition to /etc/init.d."},
        {"a content-free [ERROR] separator is never the cause",
         {"[ERROR] ", "[ERROR] real cause"},
         "[ERROR] real cause"},
        {"without an [ERROR] line, the last ERROR or FAILED line",
         {"[WARN] careful", "[2/6] Downloaded ... FAILED (interrupted)"},
         "[2/6] Downloaded ... FAILED (interrupted)"},
        {"an error before a completed step is not the cause",
         {"      [ERROR] Could not seed settings",
          "[5/6] Connected to Moonraker ... ok (update manager)",
          "      systemctl enable helixscreen failed (exit 1):",
          "        Failed to enable unit: Unit file helixscreen.service is masked.",
          "[6/6] Starting HelixScreen ... FAILED"},
         "systemctl enable helixscreen failed (exit 1):"},
        {"a completed step clears earlier errors and warnings",
         {"[ERROR] stale", "WARNING: stale", "[4/6] Set up service ... ok",
          "[5/6] Connecting to Moonraker ... FAILED (interrupted)"},
         "[5/6] Connecting to Moonraker ... FAILED (interrupted)"},
        {"a failed command outranks a later FAILED step line",
         {"      apt-get install -y unzip failed (exit 100):",
          "        E: Unable to locate package unzip", "[2/7] Installing libraries ... FAILED"},
         "apt-get install -y unzip failed (exit 100):"},
        {"a WARNING line only when nothing failed louder",
         {"ok", "WARNING: low disk"},
         "WARNING: low disk"},
        {"nothing to show", {"all fine"}, ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(UpdateChecker::install_failure_detail(row.lines) == row.shown);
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
    struct Row {
        const char* name;
        const char* archive;
        const char* install_root;
        const char* staging;
    };
    // Staging never lands inside the install tree; an unknown root leaves it beside the archive.
    const Row rows[] = {
        {"download dir is the install root", "/home/pi/helixscreen/update.tar.gz",
         "/home/pi/helixscreen", "/home/pi/.helix-update-staging"},
        {"download dir inside the install root", "/home/pi/helixscreen/dl/update.tar.gz",
         "/home/pi/helixscreen", "/home/pi/.helix-update-staging"},
        {"another partition", "/data/update.tar.gz", "/home/pi/helixscreen",
         "/data/.helix-update-staging"},
        {"parent of the install root", "/home/pi/update.tar.gz", "/home/pi/helixscreen",
         "/home/pi/.helix-update-staging"},
        {"root with a trailing slash", "/home/pi/helixscreen/update.tar.gz",
         "/home/pi/helixscreen/", "/home/pi/.helix-update-staging"},
        {"unknown root", "/data/helixscreen/update.tar.gz", "",
         "/data/helixscreen/.helix-update-staging"},
        {"archive at /", "/update.tar.gz", "", "/.helix-update-staging"},
        {"bare filename", "update.tar.gz", "", "./.helix-update-staging"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const std::string root = row.install_root;
        const std::string staging = UpdateChecker::compute_update_staging_dir(row.archive, root);
        CHECK(staging == row.staging);
        if (!root.empty() && root.back() != '/') {
            CHECK(staging != root);
            CHECK(staging.rfind(root + "/", 0) != 0);
        }
    }
}

TEST_CASE("UpdateChecker required_download_space_bytes asks for what the installer needs",
          "[update_checker]") {
    using UC = UpdateChecker;
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;

    // install.sh's extract_release refuses unless TMP_DIR's filesystem holds
    // twice the archive plus 20 MB, measured with the archive already on
    // disk beside it. The installer rounds the archive up to whole megabytes
    // and the free space down, and the installer script is extracted beside the
    // archive first: 70 + 2 x 70 + 20 + 8, and 500 + 2 x 500 + 20 + 8.
    REQUIRE(UC::required_download_space_bytes(70 * kMiB) == 238 * kMiB);
    REQUIRE(UC::required_download_space_bytes(500 * kMiB) == 1528 * kMiB);

    // A small archive stays at the safety floor.
    REQUIRE(UC::required_download_space_bytes(1024) == 50 * kMiB);

    // Unknown size: the same rule for the largest archive a release ships, 110 MB.
    REQUIRE(UC::required_download_space_bytes(0) == 358 * kMiB);
}

TEST_CASE_METHOD(HelixTestFixture, "UpdateChecker download requires a signed, cached update",
                 "[update_checker]") {
    auto& checker = UpdateChecker::instance();
    checker.init();
    checker.clear_cache();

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

TEST_CASE("UpdateChecker dismissed version logic", "[update_checker][dismissed]") {
    auto& checker = UpdateChecker::instance();
    checker.init();
    auto* config = Config::get_instance();
    struct Row {
        const char* dismissed;
        const char* asked;
        bool hidden;
    };
    const Row rows[] = {{"", "1.2.0", false},
                        {"1.2.0", "1.2.0", true},
                        {"1.2.0", "1.3.0", false},
                        {"1.2.0", "1.1.0", true}};
    for (const Row& row : rows) {
        CAPTURE(row.dismissed, row.asked);
        config->set<std::string>("/update/dismissed_version", row.dismissed);
        config->save();
        CHECK(checker.is_version_dismissed(row.asked) == row.hidden);
    }
    checker.shutdown();
}

TEST_CASE("UpdateChecker auto-check timer survives repeated start and stop",
          "[update_checker][auto_check]") {
    auto& checker = UpdateChecker::instance();
    checker.init();
    checker.stop_auto_check();
    const int before = helix::test::armed_timer_count(&checker);
    checker.start_auto_check();
    const int started = helix::test::armed_timer_count(&checker);
    CHECK(started > before);
    checker.start_auto_check();
    CHECK(helix::test::armed_timer_count(&checker) == started);
    checker.stop_auto_check();
    CHECK(helix::test::armed_timer_count(&checker) == before);
    checker.stop_auto_check();
    checker.shutdown();
}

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
    const std::string missing = tmp + "/missing_install.sh";
    const std::string first = tmp + "/first_install.sh";
    const std::string second = tmp + "/second_install.sh";

    CHECK(UpdateChecker::find_local_installer({missing}) != missing);
    create_file(first, "#!/bin/sh\n", false);
    CHECK(UpdateChecker::find_local_installer({first}) != first);
    create_file(second, "#!/bin/sh\n", true);
    CHECK(UpdateChecker::find_local_installer({missing, second}) == second);
    chmod(first.c_str(), 0755);
    CHECK(UpdateChecker::find_local_installer({first, second}) == first);

    remove_dir(tmp);
}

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

/// A release tarball in @p tmp whose helixscreen/install.sh is @p script.
std::string installer_tarball(const std::string& tmp, const std::string& script,
                              bool executable = true) {
    const std::string inner = tmp + "/helixscreen";
    mkdir(inner.c_str(), 0755);
    create_file(inner + "/install.sh", script, executable);
    const std::string cmd =
        "cd " + tmp + " && COPYFILE_DISABLE=1 tar czf release.tar.gz helixscreen/install.sh";
    REQUIRE(std::system(cmd.c_str()) == 0);
    return tmp + "/release.tar.gz";
}

/// Runs do_install() on this thread, for an install that ends before the
/// restart: test mode, a failing install.sh, a timeout. A forked child of this
/// threaded process would inherit every lock another thread held at the fork,
/// spdlog's among them, and hang on the first it took. What the install reads
/// from the process is put back when this ends.
class InProcessInstall {
  public:
    explicit InProcessInstall(const std::string& tmp)
        : checker_(UpdateChecker::instance()), settings_(checker_),
          fallback_(std::exchange(helix::app_constants::update::detail::backup_fallback_dir_ref(),
                                  tmp + "/.helixscreen")) {
        get_runtime_config()->test_mode = false;
        UpdateCheckerTestAccess::set_install_log(checker_, tmp + "/install.log");
        UpdateCheckerTestAccess::set_restart_action(checker_, [] {});
        UpdateCheckerTestAccess::set_status_hold_ms(checker_, 0, 0);
        // install.sh exits in milliseconds; the production 200 ms poll would be most of the case.
        UpdateCheckerTestAccess::set_install_poll_interval(checker_, std::chrono::milliseconds(5));
    }
    ~InProcessInstall() {
        helix::app_constants::update::detail::backup_fallback_dir_ref() = fallback_;
    }
    InProcessInstall(const InProcessInstall&) = delete;
    InProcessInstall& operator=(const InProcessInstall&) = delete;

    UpdateChecker& checker() {
        return checker_;
    }
    void run(const std::string& tarball) {
        UpdateCheckerTestAccess::do_install(checker_, tarball);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

  private:
    ScopedRuntimeConfig runtime_;
    UpdateChecker& checker_;
    UpdateCheckerTestAccess::ScopedInstallSettings settings_;
    std::string fallback_;
};

/// Set only in the process run_install_case_in_fresh_process() starts.
constexpr const char* kFreshInstallEnv = "HELIX_UPDATE_INSTALL_CHILD_CASE";

/// Runs the hidden case @p name in a fresh helix-tests process, for an install
/// that reaches its restart. That changes the process past what a case can put
/// back (the once-only restart latch, the working directory, saved config), and
/// a forked child of this threaded process would hang on any lock another
/// thread held at the fork.
void run_install_case_in_fresh_process(const char* name) {
    const helix::test::ChildRun child =
        helix::test::run_case_in_fresh_process(name, kFreshInstallEnv);
    INFO(child.output);
    CHECK(child.rc == 0);
}

/// The hidden cases run only in the process their visible case starts.
void skip_outside_fresh_install_process() {
    if (std::getenv(kFreshInstallEnv) == nullptr) {
        SKIP("runs only in the process its [do_install] case starts");
    }
}

/// The version an automatic install of 9.9.9 records for the scheduler, when
/// its install.sh exits with @p exit_code.
std::string automatic_install_records(int exit_code) {
    auto tmp = make_temp_dir("helix_install_recorded");
    REQUIRE(!tmp.empty());
    const std::string tarball =
        installer_tarball(tmp, "#!/bin/sh\nexit " + std::to_string(exit_code) + "\n");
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
    remove_dir(tmp);
    return Config::get_instance()->get<std::string>("/update/auto_installed_version", "");
}

} // namespace

TEST_CASE("do_install never runs the installer in test mode",
          "[update_checker][installer][do_install][test_mode]") {
    auto tmp = make_temp_dir("helix_install_testmode");
    REQUIRE(!tmp.empty());

    // An installer that only leaves a marker, so a missing gate shows up as the
    // marker existing rather than as anything done to the host.
    const std::string marker = tmp + "/installer_ran";
    const std::string tarball = installer_tarball(tmp, "#!/bin/sh\ntouch '" + marker + "'\n");

    {
        InProcessInstall install(tmp);
        get_runtime_config()->test_mode = true;
        install.run(tarball);
    }

    CHECK(access(marker.c_str(), F_OK) != 0);
    CHECK(access(tarball.c_str(), F_OK) != 0);

    remove_dir(tmp);
}

// [slow]: it waits out a 150 ms install timeout, the margin install.sh needs to start its child.
TEST_CASE("A timed-out install.sh is stopped together with everything it started",
          "[update_checker][installer][do_install][slow]") {
    auto tmp = make_temp_dir("helix_install_timeout");
    REQUIRE(!tmp.empty());
    // An installer stuck in a pipeline, with a child of its own still running.
    const std::string child_pid = tmp + "/child_pid";
    const std::string tarball = installer_tarball(tmp, "#!/bin/sh\nsleep 300 &\necho $! > '" +
                                                           child_pid + "'\nsleep 300\n");

    {
        InProcessInstall install(tmp);
        // Long enough for install.sh to start its child on a loaded runner.
        UpdateCheckerTestAccess::set_install_timeout(install.checker(),
                                                     std::chrono::milliseconds(150));
        install.run(tarball);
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

TEST_CASE("A program not on PATH is not run, even with one of that name in the working directory",
          "[update_checker][installer]") {
    namespace fs = std::filesystem;
    auto tmp = make_temp_dir("helix_exec_cwd");
    REQUIRE(!tmp.empty());
    const std::string ran = tmp + "/ran";
    // A shell redirect, not touch: the child's PATH names no directory with tools.
    create_file(tmp + "/helix-cwd-only-tool", "#!/bin/sh\n: > '" + ran + "'\nexit 0\n", true);
    const std::string empty_dir = tmp + "/empty";
    mkdir(empty_dir.c_str(), 0755);

    auto env = helix::ChildEnvironment::snapshot();
    env.set("PATH", empty_dir);
    const fs::path cwd = fs::current_path();
    REQUIRE(chdir(tmp.c_str()) == 0);
    const int rc = UpdateChecker::safe_exec({"helix-cwd-only-tool"}, env);
    REQUIRE(chdir(cwd.c_str()) == 0);

    CHECK(rc == 127);
    CHECK(access(ran.c_str(), F_OK) != 0);

    remove_dir(tmp);
}

TEST_CASE("An install's children get the environment the main thread planned it with",
          "[update_checker][installer][do_install]") {
    auto tmp = make_temp_dir("helix_install_env_snapshot");
    REQUIRE(!tmp.empty());
    const std::string seen = tmp + "/seen";
    const std::string tarball =
        installer_tarball(tmp, "#!/bin/sh\nprintf '%s' \"${HELIX_ENV_SNAPSHOT_PROBE-unset}\" > '" +
                                   seen + "'\nexit 1\n");

    {
        helix::ScopedEnv probe("HELIX_ENV_SNAPSHOT_PROBE", nullptr);
        InProcessInstall install(tmp);
        // The plan is made on the main thread; the install runs later, on the
        // download worker, while the main thread may have changed environ.
        const auto worker = UpdateCheckerTestAccess::make_download_worker(install.checker());
        setenv("HELIX_ENV_SNAPSHOT_PROBE", "set-after-planning", 1);
        UpdateCheckerTestAccess::do_install_as(install.checker(), worker, tarball);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    std::ifstream in(seen);
    std::string value((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(value == "unset");

    remove_dir(tmp);
}

TEST_CASE("A failed manual install hands install.sh what it needs and cleans up after it",
          "[update_checker][installer][do_install][sentinel][rollback]") {
    auto tmp = make_temp_dir("helix_install_failed");
    REQUIRE(!tmp.empty());
    const std::string fallback = tmp + "/.helixscreen";
    const std::string sentinel = fallback + "/self_restart_sentinel";
    const std::string guard = tmp + "/rollback";
    const std::string armed = guard + "/update_rollback.armed";
    mkdir(fallback.c_str(), 0755);
    mkdir(guard.c_str(), 0755);
    create_file(armed, "install_dir=/x\n", false);

    // The installer records what it was told and what it found, then exits 3. The app
    // names its pid once the fork returns, so it waits (5 s at most) for the sentinel.
    const std::string tarball = installer_tarball(
        tmp, "#!/bin/sh\necho from-installer\n"
             "printf '%s %s' \"${HELIX_APP_PLATFORM-unset}\" \"${HELIX_SELF_UPDATE-unset}\" > '" +
                 tmp + "/platform'\n{ [ -e '" + armed +
                 "' ] && echo armed || echo disarmed; } > '" + tmp + "/trial'\n" +
                 "i=0; while [ ! -s '" + sentinel +
                 "' ] && [ $i -lt 500 ]; do sleep 0.01; i=$((i+1)); done\n{ cat '" + sentinel +
                 "' 2>/dev/null || echo missing; echo \"self=$$\"; } > '" + tmp +
                 "/sentinel_seen'\nexit 3\n");
    const auto lines_of = [&tmp](const std::string& name) {
        std::ifstream in(tmp + "/" + name);
        std::pair<std::string, std::string> lines;
        std::getline(in, lines.first);
        std::getline(in, lines.second);
        return lines;
    };

    {
        helix::ScopedEnv no_platform("HELIX_APP_PLATFORM", nullptr);
        helix::ScopedEnv no_self_update("HELIX_SELF_UPDATE", nullptr);
        helix::ScopedEnv rollback_dir("HELIX_ROLLBACK_DIR", guard.c_str());
        InProcessInstall install(tmp);
        auto& checker = install.checker();
        checker.init();
        // Unwritable even for root, so the log takes the fallback beside the backups.
        UpdateCheckerTestAccess::set_install_log(checker, "/proc/helix-no-such-dir/install.log");
        install.run(tarball); // a manual (user) install

        CHECK(checker.get_download_status() == UpdateChecker::DownloadStatus::Error);
        CHECK(checker.get_download_error() == "install.sh returned error code 3");
        CHECK_FALSE(UpdateCheckerTestAccess::installing(checker));
        // Set for install.sh alone: the app's own environment stays as it was.
        CHECK(std::getenv("HELIX_APP_PLATFORM") == nullptr);
        CHECK(std::getenv("HELIX_SELF_UPDATE") == nullptr);
    }

    REQUIRE_FALSE(helix::platform::current_key().empty());
    CHECK(lines_of("platform").first == helix::platform::current_key() + " 1");
    // The automatic update's rollback trial ends before a manual install runs.
    CHECK(lines_of("trial").first == "disarmed");
    CHECK(access(armed.c_str(), F_OK) != 0);
    // The sentinel names install.sh while it runs; no restart follows a failure.
    const auto [named, self] = lines_of("sentinel_seen");
    CHECK(self == "self=" + named);
    CHECK(access(sentinel.c_str(), F_OK) != 0);
    CHECK(lines_of(".helixscreen/helixscreen-install.log").first == "from-installer");
    CHECK(access((tarball + ".install.log").c_str(), F_OK) != 0);

    remove_dir(tmp);
}

// [slow]: a fresh helix-tests process and its install take about 0.3 s.
TEST_CASE("A reconnect during the restart hold keeps the sentinel of a successful install",
          "[update_checker][installer][do_install][sentinel][slow]") {
    run_install_case_in_fresh_process("install child: a reconnect during the restart hold");
}

TEST_CASE("install child: a reconnect during the restart hold", "[.update_install_child]") {
    skip_outside_fresh_install_process();
    auto tmp = make_temp_dir("helix_install_hold");
    REQUIRE(!tmp.empty());
    const std::string fallback = tmp + "/.helixscreen";
    const std::string sentinel = fallback + "/self_restart_sentinel";
    const std::string legacy = tmp + "/helixscreen_self_restart";
    const std::string tarball = installer_tarball(tmp, "#!/bin/sh\nexit 0\n");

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
            sentinel, std::filesystem::file_time_type::clock::now() - std::chrono::seconds(60), ec);
        helix::test::FakeMoonrakerClient client;
        checker.settle_sentinel_after_connect(client);
    });
    UpdateCheckerTestAccess::set_status_hold_ms(checker, 0, 0);
    // No main loop drains the queued restart, so the worker's own restart is the one that fires.
    UpdateCheckerTestAccess::set_restart_marshal_timeout_ms(checker, 0);
    UpdateCheckerTestAccess::do_install(checker, tarball);
    CHECK(access(sentinel.c_str(), F_OK) == 0);
    // The legacy sentinel lands at its configured path, never the host's /tmp.
    CHECK(access(legacy.c_str(), F_OK) == 0);

    remove_dir(tmp);
}

// [slow]: a fresh helix-tests process and its install take about 0.3 s.
TEST_CASE("An automatic install that fails after its swap arms the guard from the swap note",
          "[update_checker][installer][do_install][rollback][slow]") {
    run_install_case_in_fresh_process(
        "install child: an automatic install that fails after its swap");
}

TEST_CASE("install child: an automatic install that fails after its swap",
          "[.update_install_child]") {
    skip_outside_fresh_install_process();
    auto tmp = make_temp_dir("helix_install_swapped");
    REQUIRE(!tmp.empty());
    const std::string guard = tmp + "/rollback";
    mkdir(guard.c_str(), 0755);
    const std::string previous = tmp + "/helixscreen-app.old";
    // An installer that swapped the tree (and says so), then failed.
    const std::string tarball =
        installer_tarball(tmp, "#!/bin/sh\nprintf 'previous_dir=%s\\n' '" + previous +
                                   "' > \"$HELIX_UPDATE_SWAPPED_FILE\"\nexit 1\n");

    ScopedRuntimeConfig scoped_config;
    get_runtime_config()->test_mode = false;
    helix::ScopedEnv rollback_dir("HELIX_ROLLBACK_DIR", guard.c_str());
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

    std::ifstream in(guard + "/update_rollback.armed");
    std::string marker((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(marker.find("install_dir=" + tmp + "/helixscreen-app\n") != std::string::npos);
    CHECK(marker.find("previous_dir=" + previous + "\n") != std::string::npos);
    CHECK(access((guard + "/update_rollback.swapped").c_str(), F_OK) != 0);

    remove_dir(tmp);
}

// [slow]: a fresh helix-tests process and its install take about 0.3 s.
TEST_CASE("An automatic install that succeeds records its version for the scheduler",
          "[update_checker][installer][do_install][auto_update][slow]") {
    run_install_case_in_fresh_process("install child: an automatic install that succeeds");
}

TEST_CASE("install child: an automatic install that succeeds", "[.update_install_child]") {
    skip_outside_fresh_install_process();
    CHECK(automatic_install_records(0) == "9.9.9");
}

// [slow]: a fresh helix-tests process and its install take about 0.3 s.
TEST_CASE("An automatic install that fails records nothing for the scheduler",
          "[update_checker][installer][do_install][auto_update][slow]") {
    run_install_case_in_fresh_process("install child: an automatic install that fails");
}

TEST_CASE("install child: an automatic install that fails", "[.update_install_child]") {
    skip_outside_fresh_install_process();
    CHECK(automatic_install_records(1).empty());
}

TEST_CASE("extract_installer_from_tarball: tarball with install.sh",
          "[update_checker][installer][do_install]") {
    auto tmp = make_temp_dir("helix_extract_test");
    REQUIRE(!tmp.empty());

    SECTION("extracts install.sh and makes it executable whatever the archive says") {
        const std::string tarball = installer_tarball(tmp, "#!/bin/sh\nexit 0\n", false);
        const std::string extract_dir = tmp + "/extracted";
        mkdir(extract_dir.c_str(), 0750);

        const auto result = UpdateChecker::extract_installer_from_tarball(
            tarball, extract_dir, helix::ChildEnvironment::snapshot());

        REQUIRE(result.find("install.sh") != std::string::npos);
        REQUIRE(access(result.c_str(), X_OK) == 0);
    }

    SECTION("returns empty when install.sh is absent from tarball") {
        // Tarball with only the binary — no install.sh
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

        auto result = UpdateChecker::extract_installer_from_tarball(
            tarball, extract_dir, helix::ChildEnvironment::snapshot());
        REQUIRE(result.empty()); // no installer → empty, triggers find_local_installer fallback
    }

    SECTION("returns empty when tarball does not exist") {
        std::string extract_dir = tmp + "/extracted3";
        mkdir(extract_dir.c_str(), 0750);

        auto result = UpdateChecker::extract_installer_from_tarball(
            tmp + "/nonexistent.tar.gz", extract_dir, helix::ChildEnvironment::snapshot());
        REQUIRE(result.empty());
    }

    remove_dir(tmp);
}

TEST_CASE("extract_installer_from_tarball: works with empty PATH (systemd)",
          "[update_checker][installer][do_install][path]") {
    // systemd services run with a minimal PATH, so the tools are resolved by absolute
    // path: a bare name would exit 127 and read as "Installer not found".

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
        result = UpdateChecker::extract_installer_from_tarball(tarball, tmp,
                                                               helix::ChildEnvironment::snapshot());
    }

    remove_dir(tmp);

    // Must succeed: resolve_tool() finds tar/cp/gunzip via absolute paths
    REQUIRE(!result.empty());
}

TEST_CASE("platform table names each platform and says what it is", "[update_checker][platform]") {
    // Exact display names: the debug bundle dashboard parses them. A printer_hardware
    // name is compared against the user's printer pick; self-update checks the ELF.
    struct Row {
        const char* key;
        const char* display_name;
        bool elf;
        bool printer_hardware;
    };
    const Row rows[] = {
        {"pi", "Raspberry Pi", true, false},
        {"pi32", "Raspberry Pi (32-bit)", true, false},
        {"x86", "x86 Desktop", true, false},
        {"x86-desktop", "x86 Linux Desktop (windowed)", true, false},
        {"ad5m", "FlashForge Adventurer 5M", true, true},
        {"ad5x", "FlashForge Adventurer 5X", true, true},
        {"mips", "MIPS (K1 series / AD5X)", true, true},
        {"k1", "Creality K1", true, true},
        {"k2", "Creality K2", true, true},
        {"cc1", "Elegoo Centauri Carbon", true, true},
        {"armv7", "ARMv7 (AD5M / Centauri Carbon)", true, true},
        {"snapmaker-u1", "Snapmaker U1", true, true},
        {"esp32", "BTT K-Touch", false, false},
        {"android", "Android", false, false},
        {"ios", "iOS", false, false},
    };
    for (const Row& row : rows) {
        INFO("platform key: " << row.key);
        const auto* info = helix::platform::find(row.key);
        REQUIRE(info != nullptr);
        CHECK(helix::platform::display_name(row.key) == row.display_name);
        CHECK((info->elf_class != 0) == row.elf);
        CHECK(info->has_printer_hardware == row.printer_hardware);
    }
    // Unknown keys fall back to the key itself.
    CHECK(helix::platform::display_name("unknown-platform") == "unknown-platform");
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
// So `unzip -t` as the primary check would fail every AD5M and K1 update on an
// intact download. verify_zip_integrity() prefers python3's zipfile.testzip(), which behaves
// identically everywhere.
//
// NOTE: the Unverifiable path (python present but built without zlib, as on the
// AD5M, or no tools at all) cannot be exercised here -- verify_zip_integrity
// resolves python3/unzip from absolute system directories, so a test cannot
// shadow them via PATH. That path is covered by the installer's bats suite
// ("python has no zlib (AD5M)").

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
            CHECK(UpdateChecker::verify_zip_integrity(path, helix::ChildEnvironment::snapshot()) ==
                  r.expected);
        }
    }
}

// Zip member extraction / tool availability
//
// Not every platform ships `unzip`: the Creality K2's OpenWrt firmware has no
// unzip binary and no BusyBox unzip applet, only python3 with zipfile+zlib.
//
// NOTE: these tests exercise whichever tool the host actually has (unzip on
// dev/CI machines). The python fallback cannot be forced here — the
// implementation resolves tools from absolute system directories, so a test
// cannot shadow them via PATH.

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
        REQUIRE(UpdateChecker::extract_zip_member(zip, dir, "helixscreen/install.sh",
                                                  helix::ChildEnvironment::snapshot()) == 0);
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
        REQUIRE(UpdateChecker::extract_zip_member(zip, dir, "bin/helix-screen",
                                                  helix::ChildEnvironment::snapshot()) == 0);
        CHECK(access((dir + "/bin/helix-screen").c_str(), X_OK) == 0);
    }
    SECTION("a member that is not in the archive fails") {
        REQUIRE(make_valid_zip(zip));
        CHECK(UpdateChecker::extract_zip_member(zip, dir, "no/such/member",
                                                helix::ChildEnvironment::snapshot()) != 0);
    }
}

// release_info.json self-repair (prestonbrown/helixscreen#993)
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

TEST_CASE("repair_release_info: missing file in a non-deployed tree is left alone",
          "[update_checker][release_info]") {
    // A dev build resolves its install root to the SOURCE CHECKOUT. Creating the
    // file whenever it is absent would drop an untracked release_info.json into
    // the repo on every run.
    auto tmp = make_temp_dir("helix_relinfo_nodeploy");
    REQUIRE(!tmp.empty());

    REQUIRE(UpdateChecker::repair_release_info(tmp) == UpdateChecker::ReleaseInfoRepair::Absent);
    REQUIRE_FALSE(std::filesystem::exists(tmp + "/release_info.json"));

    // Bind-mounted layouts resolve to "": nothing to guess at.
    CHECK(UpdateChecker::repair_release_info("") == UpdateChecker::ReleaseInfoRepair::Absent);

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

// Channel version relation: a channel behind the install is still an offer, so
// someone switching from devel back to stable is not told they are up to date.

TEST_CASE("compare_channel_version orders the channel against the install",
          "[update_checker][version][channel]") {
    struct Row {
        const char* installed;
        const char* offered;
        ChannelVersionRelation relation;
    };
    const Row rows[] = {
        {"1.0.0", "1.1.0", ChannelVersionRelation::Newer},
        // Components order numerically, not as text.
        {"99.99.99", "100.0.0", ChannelVersionRelation::Newer},
        {"1.1.0", "1.0.4", ChannelVersionRelation::Older},
        {"2.0.0", "1.9.9", ChannelVersionRelation::Older},
        {"2.5.3", "2.5.3", ChannelVersionRelation::Same},
        // Garbled on either side is never a "switch" to offer.
        {"1.0.0", "", ChannelVersionRelation::Unknown},
        {"", "1.0.0", ChannelVersionRelation::Unknown},
        {"1.0.0", "not-a-version", ChannelVersionRelation::Unknown},
        {"invalid", "1.0.0", ChannelVersionRelation::Unknown},
        {"1.1.0-dev1", "1.1.0-dev2", ChannelVersionRelation::Newer},
        {"1.1.0-beta.2", "1.1.0-beta.11", ChannelVersionRelation::Newer},
        {"1.1.0-beta.11", "1.1.0-beta.2", ChannelVersionRelation::Older},
        {"1.1.0-beta.1", "1.1.0-beta.1", ChannelVersionRelation::Same},
        {"1.0.0-beta", "1.0.0", ChannelVersionRelation::Newer},
        {"1.1.0", "1.1.0-rc.1", ChannelVersionRelation::Older},
    };
    for (const Row& row : rows) {
        CAPTURE(row.installed, row.offered);
        CHECK(compare_channel_version(row.installed, row.offered) == row.relation);
    }
}

// GitHub-fallback asset selection (drives self-update on the fallback path)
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

// Download worker lifetime: the LVGL thread never waits on it. The worker sits in
// libhv's synchronous requests::downloadFile(), with a one hour timeout and no abort
// hook, and cancelling only sets a flag it reads after the transfer returns.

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

    // The trap: UpdatesSettingsOverlay::hide_update_download_modal() resets the
    // status to Idle at once, while the worker is still inside its blocking
    // transfer. The enum then says "nothing is happening" and only the worker's
    // own liveness tells the truth. A real Cancel ends the transfer within about
    // a second, which a loaded host can outlast before start_download() runs, so
    // the transfer is left running here and the worker stays parked for as long
    // as the case needs it.
    checker.report_download_status(UpdateChecker::DownloadStatus::Idle, 0, "");
    REQUIRE(checker.get_download_status() == UpdateChecker::DownloadStatus::Idle);
    REQUIRE(checker.download_in_flight()); // the enum lies; worker liveness does not

    // Safety net so a regression fails instead of hanging the suite for an hour.
    server.arm_release_after(std::chrono::seconds(4));

    const auto t0 = std::chrono::steady_clock::now();
    checker.start_download(); // ran on the LVGL thread in production
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    server.cancel_armed_release();

    // Anything near the 4s release delay means it waited on the worker.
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
                 "UpdateChecker shutdown leaves a stalled download behind for good",
                 "[update_checker][download][shutdown][slow]") {
    auto& checker = UpdateChecker::instance();
    StalledHttpServer server;
    arm_stalled_download(checker, server);

    // Safety net: a shutdown() that joins the stuck worker ends when the socket closes.
    server.arm_release_after(std::chrono::seconds(6));
    const auto t0 = std::chrono::steady_clock::now();
    checker.shutdown();
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    server.cancel_armed_release();

    // Quitting or restarting mid-download must not wait on libhv.
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() < 2500);
    REQUIRE(checker.download_in_flight());

    // A new printer session starts in this process. init() clears the checker's own
    // shutdown and cancel flags; that must not revive the abandoned worker.
    checker.init();
    server.release();
    CHECK(wait_until_true([&] { return !checker.download_in_flight(); }, std::chrono::seconds(20)));
    helix::ui::UpdateQueue::instance().drain();

    // It reports nothing: the status is the Idle shutdown() left, not its failure.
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
    const std::string tarball =
        installer_tarball(tmp, "#!/bin/sh\ntouch '" + tmp + "/ran'\nexit 0\n");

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

// [slow]: a fresh helix-tests process and its install take about 0.6 s.
TEST_CASE("A successful install shows Installing then the terminal frames then restarts",
          "[update_checker][installer][do_install][restart][slow]") {
    run_install_case_in_fresh_process("install child: a successful install's frames and restart");
}

TEST_CASE("install child: a successful install's frames and restart", "[.update_install_child]") {
    skip_outside_fresh_install_process();
    auto tmp = make_temp_dir("helix_install_success_report");
    REQUIRE(!tmp.empty());
    // The installer takes a moment, so Installing is on screen a while.
    const std::string tarball = installer_tarball(tmp, "#!/bin/sh\nsleep 0.3\nexit 0\n");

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
    lv_observer_t* watcher = lv_subject_add_observer(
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
    lv_observer_delete(watcher);

    const auto shown = [&](UpdateChecker::DownloadStatus status) {
        return std::find(seen.begin(), seen.end(), static_cast<int>(status)) != seen.end();
    };
    CHECK(restarted.load());
    CHECK(shown(UpdateChecker::DownloadStatus::Installing));
    CHECK(status_at_restart.load() == static_cast<int>(UpdateChecker::DownloadStatus::Restarting));
    CHECK(shown(UpdateChecker::DownloadStatus::Complete));
    std::remove(helix::app_constants::update::update_restart_marker_path().c_str());

    remove_dir(tmp);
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

TEST_CASE_METHOD(GlobalPrintStateFixture, "UpdateChecker drops what a stale download worker queues",
                 "[update_checker][download][shutdown]") {
    auto& checker = UpdateChecker::instance();
    checker.init();
    const auto finished_worker = [&checker] {
        UpdateCheckerTestAccess::arm_tail_worker(checker, [](const auto&) {});
        const auto worker = UpdateCheckerTestAccess::live_worker(checker);
        REQUIRE(worker);
        REQUIRE(wait_until_true([&] { return !checker.download_in_flight(); },
                                std::chrono::seconds(5)));
        return worker;
    };

    // A worker that started before shutdown() carries that run's generation, and a
    // later init() does not bring the generation back.
    const auto stale = finished_worker();
    checker.shutdown();
    checker.init();

    bool ran = false;
    UpdateCheckerTestAccess::queue_as_worker(*stale, "test::stale_worker_call",
                                             [&ran]() { ran = true; });
    UpdateCheckerTestAccess::report_as_worker(checker, *stale,
                                              UpdateChecker::DownloadStatus::Error);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(ran);
    CHECK(checker.get_download_status() == UpdateChecker::DownloadStatus::Idle);

    // The same call from the session's own worker runs, on the main thread.
    const auto live = finished_worker();
    UpdateCheckerTestAccess::queue_as_worker(*live, "test::live_worker_call",
                                             [&ran]() { ran = true; });
    CHECK_FALSE(ran);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(ran);
}

// moonraker.conf channel sync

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

TEST_CASE("Only the mod's user include is editable where a firmware mod owns moonraker.conf",
          "[update_checker][moonraker_channel][2147]") {
    CHECK(UpdateChecker::stanza_file_editable("mod_data/user.moonraker.conf", true));
    CHECK(UpdateChecker::stanza_file_editable("user.moonraker.conf", true));
    CHECK_FALSE(UpdateChecker::stanza_file_editable("moonraker.conf", true));
    CHECK_FALSE(UpdateChecker::stanza_file_editable("mod/moonraker.conf", true));
    CHECK(UpdateChecker::stanza_file_editable("moonraker.conf", false));
    CHECK(UpdateChecker::stanza_file_editable("mainsail.conf", false));
}

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync brings the stanza to what the channel needs",
                 "[update_checker][moonraker_channel][update_channel_sync][2147]") {
    struct Row {
        const char* name;
        std::string file;
        int channel; // 0 stable, 1 beta, 2 dev
        const char* running;
        std::string after;
        int writes; // uploads and restarts
    };
    const char* dotted = "/opt/./helixscreen/";
    const char* tilde = "~/helixscreen"; // read under HOME, as Moonraker does
    const auto row = GENERATE_COPY(values<Row>({
        // A prerelease on stable keeps it off: Moonraker would offer an older release.
        {"back on, with the installer's text", stanza_fixture("off.conf"), 0, "1.1.0",
         stanza_fixture("on.conf"), 1},
        {"off on beta", conf("stable"), 1, "1.1.0", off("stable"), 1},
        {"off on dev", conf("stable"), 2, "1.1.0", off("stable"), 1},
        {"naming beta, off naming stable", conf("beta"), 1, "1.1.0", off("stable"), 1},
        {"held to stable", conf("beta"), 0, "1.1.0", conf("stable"), 1},
        {"off for a prerelease on stable", conf("stable"), 0, "1.1.0-rc.5", off("stable"), 1},
        {"stays off for a prerelease", off("stable"), 0, "1.1.0-rc.5", off("stable"), 0},
        {"path matched canonically", conf("stable", dotted), 1, "1.1.0", off("stable", dotted), 1},
        {"path under ~", conf("stable", tilde), 1, "1.1.0", off("stable", tilde), 1},
    }));
    INFO(row.name);
    helix::ScopedEnv home("HOME", "/opt");
    Config::get_instance()->set<bool>("/beta_features", false);
    UpdateCheckerTestAccess::set_running_version(UpdateChecker::instance(), row.running);
    seed(row.file);
    set_app_channel(row.channel);

    CHECK(sync() == row.after);
    CHECK(api.xfers_.uploads == row.writes);
    CHECK(api.restarts == row.writes);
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

TEST_CASE_METHOD(ChannelSyncFixture, "Channel sync writes nothing where it has no business",
                 "[update_checker][moonraker_channel][update_channel_sync]") {
    struct Row {
        const char* name;
        std::string file;
        std::string included; // conf.d/helix.conf, when not empty
        int channel;
        bool external; // updates are managed outside the app
        const char* root;
        const char* moonraker;
    };
    const char* other = "/home/pi/helixscreen";
    const char* local = "http://127.0.0.1:7125";
    const auto row = GENERATE_COPY(values<Row>({
        {"already listed on stable", conf("stable"), "", 0, false, kInstallRoot, local},
        {"already off on beta", off("stable"), "", 1, false, kInstallRoot, local},
        {"no stanza is never created", "[server]\nhost: 0.0.0.0\n", "", 0, false, kInstallRoot,
         local},
        {"another install's included stanza", "[include conf.d/*.conf]\n", conf("stable", other), 1,
         false, kInstallRoot, local},
        {"another install's listed stanza", conf("stable", other), "", 1, false, kInstallRoot,
         local},
        {"another install's switched-off stanza", off("stable", other), "", 0, false, kInstallRoot,
         local},
        {"this install's directory is unknown", conf("stable"), "", 1, false, "", local},
        {"managed outside the app, listed on beta", conf("stable"), "", 1, true, kInstallRoot,
         local},
        {"managed outside the app, off on stable", off("stable"), "", 0, true, kInstallRoot, local},
        // TEST-NET-3, never this host.
        {"a remote Moonraker", conf("stable"), "", 1, false, kInstallRoot,
         "http://203.0.113.7:7125"},
    }));
    INFO(row.name);
    if (row.external) {
        UpdateCheckerTestAccess::set_externally_managed_probe(UpdateChecker::instance(),
                                                              [] { return true; });
    }
    if (row.included.empty()) {
        seed(row.file);
    } else {
        seed_files({{"moonraker.conf", row.file}, {"conf.d/helix.conf", row.included}});
    }
    set_app_channel(row.channel);
    install_root = row.root;
    api.set_http_base_url(row.moonraker);

    CHECK(sync() == row.file);
    CHECK(api.xfers_.get_uploaded_config("conf.d/helix.conf").value_or("") == row.included);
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

// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_helix_plugin_installer.cpp
 * @brief Unit tests for HelixPluginInstaller
 *
 * Tests cover:
 * 1. Local moonraker detection (is_local_moonraker)
 * 2. Preference management (should_prompt_install, set_install_declined)
 * 3. Install script path resolution
 * 4. Remote install command generation
 * 5. Running install.sh: exit codes, timeout, arguments - always a stub in a
 *    temp dir (SandboxedInstaller), never the repository's script
 */

#include "../../include/config.h"
#include "../../include/helix_plugin_installer.h"
#include "../../include/helix_version.h"
#include "../test_helpers/helix_plugin_installer_test_access.h"
#include "../test_helpers/install_tree_fixture.h"
#include "../test_helpers/plugin_script_sandbox.h"
#include "../test_helpers/scoped_board.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/unique_temp_dir.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

struct InstallerHolder {
    HelixPluginInstaller installer;
};

/// An installer whose install.sh lookup is confined to an empty temp dir, so
/// nothing a test does can reach the repository's moonraker-plugin/install.sh.
struct SandboxedInstaller : InstallerHolder, helix::test::PluginScriptSandbox {
    SandboxedInstaller() : PluginScriptSandbox(installer) {}
};

} // namespace

TEST_CASE("HelixPluginInstaller reads its URL source at decision time", "[plugin_installer]") {
    HelixPluginInstaller installer;
    std::string live;
    installer.set_url_source([&live]() { return live; });

    CHECK_FALSE(installer.has_moonraker_url());
    CHECK_FALSE(installer.is_local_moonraker());

    live = "ws://127.0.0.1:7125/websocket";
    CHECK(installer.has_moonraker_url());
    CHECK(installer.is_local_moonraker());

    live = "ws://203.0.113.7:7125/websocket";
    CHECK_FALSE(installer.is_local_moonraker());
}

TEST_CASE("HelixPluginInstaller is_local_moonraker WSS handling", "[plugin_installer]") {
    SECTION("is_local_moonraker answers from the URL the installer was given") {
        // The predicate itself is tested once, in test_host_identity.cpp. What
        // belongs here is the wiring: that the installer names the host from its
        // own URL and refuses to claim locality when it cannot.
        helix::HelixPluginInstaller installer;

        installer.set_url_source([] { return std::string("ws://localhost:7125/websocket"); });
        REQUIRE(installer.is_local_moonraker());
        installer.set_url_source([] { return std::string("ws://127.0.0.1:7125/websocket"); });
        REQUIRE(installer.is_local_moonraker());
        installer.set_url_source([] { return std::string("ws://[::1]:7125/websocket"); });
        REQUIRE(installer.is_local_moonraker());

        // 203.0.113.0/24 is TEST-NET-3 (RFC 5737) — reserved for documentation
        // and never assigned to a real interface, so this stays remote on any
        // machine. An RFC1918 literal would not: is_moonraker_on_same_host()
        // scans local interfaces, and a dev box or CI runner can legitimately
        // hold 192.168.x.x.
        installer.set_url_source([] { return std::string("ws://203.0.113.7:7125/websocket"); });
        REQUIRE_FALSE(installer.is_local_moonraker());

        // No URL at all is not evidence of locality — auto-install must not fire.
        installer.set_url_source([] { return std::string(""); });
        REQUIRE_FALSE(installer.is_local_moonraker());
    }

    SECTION("is_local_moonraker works with WSS URLs") {
        helix::HelixPluginInstaller installer;

        // WSS localhost should be detected as local
        installer.set_url_source([] { return std::string("wss://localhost:7125/websocket"); });
        REQUIRE(installer.is_local_moonraker() == true);

        installer.set_url_source([] { return std::string("wss://127.0.0.1:7125/websocket"); });
        REQUIRE(installer.is_local_moonraker() == true);

        // WSS remote should not be detected as local
        installer.set_url_source([] { return std::string("wss://192.168.1.100:7125/websocket"); });
        REQUIRE(installer.is_local_moonraker() == false);
    }
}

// ============================================================================
// Test: HelixPluginInstaller Class
// ============================================================================

TEST_CASE("HelixPluginInstaller", "[plugin_installer]") {
    SECTION("is_local_moonraker detects localhost connections") {
        helix::HelixPluginInstaller installer;

        // Test with various URL patterns
        // Note: is_local_moonraker() uses the API's connected URL

        // When not connected, should return false
        REQUIRE(installer.is_local_moonraker() == false);

        // When set to localhost, should return true
        installer.set_url_source([] { return std::string("ws://localhost:7125/websocket"); });
        REQUIRE(installer.is_local_moonraker() == true);

        installer.set_url_source([] { return std::string("ws://127.0.0.1:7125/websocket"); });
        REQUIRE(installer.is_local_moonraker() == true);

        installer.set_url_source([] { return std::string("ws://[::1]:7125/websocket"); });
        REQUIRE(installer.is_local_moonraker() == true);

        // When set to remote, should return false
        installer.set_url_source([] { return std::string("ws://192.168.1.100:7125/websocket"); });
        REQUIRE(installer.is_local_moonraker() == false);

        installer.set_url_source([] { return std::string("ws://printer.local:7125/websocket"); });
        REQUIRE(installer.is_local_moonraker() == false);
    }

    SECTION("get_remote_install_command pins the command to this app's release") {
        helix::HelixPluginInstaller installer;
        const std::string ref = plugin_release_ref(helix_version());

        CHECK(installer.get_remote_install_command() == plugin_remote_install_command(ref));
    }
}

TEST_CASE("plugin_release_ref names the release tag of an app version", "[plugin_installer]") {
    CHECK(plugin_release_ref("1.2.0") == "v1.2.0");
    CHECK(plugin_release_ref("1.1.0-beta.10") == "v1.1.0-beta.10");
    CHECK(plugin_release_ref("1.1.0-beta+abc1234") == "v1.1.0-beta");
    // A build that is no release reads its plugin from main.
    CHECK(plugin_release_ref("dev") == "main");
    CHECK(plugin_release_ref("") == "main");
}

TEST_CASE("parse_plugin_version reads helix_print.py's PLUGIN_VERSION line", "[plugin_installer]") {
    CHECK(parse_plugin_version("import os\n\nPLUGIN_VERSION = \"1.2.0\"\n") == "1.2.0");
    CHECK(parse_plugin_version("PLUGIN_VERSION = \"2.0.0-rc1\"\nx = 1\n") == "2.0.0-rc1");
    // Only an assignment at the start of a line counts, not a mention.
    CHECK(parse_plugin_version("log(f\"v{PLUGIN_VERSION}\")\n# PLUGIN_VERSION = \"9\"\n") == "");
    CHECK(parse_plugin_version("PLUGIN_VERSION = \"unterminated\nnext\n") == "");
    CHECK(parse_plugin_version("") == "");
}

TEST_CASE("decide_plugin_self_heal: what the startup check does about the plugin",
          "[plugin_installer]") {
    PluginSelfHealFacts f;
    f.local = true;
    f.bundled_version = "1.2.0";
    f.reported_version = "1.2.0";

    SECTION("a link this app re-pointed needs a restart to load the plugin") {
        f.link = PluginLinkCheck::Relinked;
        f.reported_version = ""; // a dangling link loaded nothing
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::RestartNow);
    }
    SECTION("a current link running the version this app ships is left alone") {
        f.link = PluginLinkCheck::Current;
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::Nothing);
    }
    SECTION("a current link running another version is reloaded") {
        f.link = PluginLinkCheck::Current;
        f.reported_version = "1.1.0";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::RestartNow);
    }
    SECTION("a restart waits while a job holds the machine") {
        f.link = PluginLinkCheck::Relinked;
        f.job_holds = true;
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::WaitForJob);
    }
    SECTION("a plugin this app did not find installed is never touched, only reported") {
        f.link = PluginLinkCheck::NotOurs;
        f.reported_version = "1.1.0";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::ReportOnly);
        f.job_holds = true;
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::ReportOnly);
        f.reported_version = "1.2.0";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::Nothing);
    }
    SECTION("a failed relink restarts nothing") {
        f.link = PluginLinkCheck::Failed;
        f.reported_version = "1.1.0";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::Nothing);
    }
    SECTION("an unknown version on either side is no mismatch") {
        f.link = PluginLinkCheck::Current;
        f.bundled_version = "";
        f.reported_version = "1.1.0";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::Nothing);
    }
    SECTION("a mismatch an earlier start already restarted for is not restarted for again") {
        f.link = PluginLinkCheck::Current;
        f.reported_version = "1.1.0";
        f.moonraker_process = "boot/3011@9000";
        f.memory.restarted_for_bundled = "1.2.0";
        f.memory.restarted_for_reported = "1.1.0";
        f.memory.restarted_moonraker = "boot/3011@9000";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::GiveUp);
        // ... nor while a job holds the machine.
        f.job_holds = true;
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::GiveUp);
    }
    SECTION("a new Moonraker process gets a fresh attempt at a pair already tried (#2252)") {
        f.link = PluginLinkCheck::Current;
        f.reported_version = "1.1.0";
        f.memory.restarted_for_bundled = "1.2.0";
        f.memory.restarted_for_reported = "1.1.0";
        f.memory.restarted_moonraker = "boot/273@100";
        f.moonraker_process = "boot/4120@20000";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::RestartNow);
        // A memory kept before the process was recorded is a new attempt too.
        f.memory.restarted_moonraker.clear();
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::RestartNow);
    }
    SECTION("a new version pair gets one fresh attempt") {
        f.link = PluginLinkCheck::Current;
        f.reported_version = "1.1.0";
        f.memory.restarted_for_bundled = "1.1.5"; // the app updated since
        f.memory.restarted_for_reported = "1.1.0";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::RestartNow);
        f.memory.restarted_for_bundled = "1.2.0";
        f.memory.restarted_for_reported = "1.0.9"; // the plugin moved since
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::RestartNow);
    }
    SECTION("a re-pointed link restarts even for a pair already tried") {
        f.link = PluginLinkCheck::Relinked;
        f.reported_version = "1.1.0";
        f.memory.restarted_for_bundled = "1.2.0";
        f.memory.restarted_for_reported = "1.1.0";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::RestartNow);
    }
    SECTION("a link re-pointed at the same file again after its restart is not restarted for") {
        f.link = PluginLinkCheck::Relinked;
        f.plugin_file = "/opt/helixscreen/moonraker-plugin/helix_print.py";
        f.memory.relinked_for = f.plugin_file;
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::GiveUp);
        f.job_holds = true;
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::GiveUp);
        // A link re-pointed at another file is a new problem.
        f.job_holds = false;
        f.memory.relinked_for = "/home/pi/helixscreen/moonraker-plugin/helix_print.py";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::RestartNow);
    }
    SECTION("a running plugin newer than the one this app ships is kept, whatever the link") {
        f.bundled_version = "1.4.1";
        f.reported_version = "1.5.0";
        for (const auto link : {PluginLinkCheck::Current, PluginLinkCheck::Relinked,
                                PluginLinkCheck::NotOurs, PluginLinkCheck::Failed}) {
            f.link = link;
            CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::KeepNewer);
        }
        f.job_holds = true;
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::KeepNewer);
        // A remote one is not reported as a mismatch to fix by downgrading.
        f.local = false;
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::KeepNewer);
    }
    SECTION("versions compare numerically and by prerelease, not as text") {
        f.link = PluginLinkCheck::Current;
        f.bundled_version = "1.9.0";
        f.reported_version = "1.10.0";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::KeepNewer);
        f.reported_version = "1.5.0-dev.3";
        f.bundled_version = "1.4.1";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::KeepNewer);
        // Older is reloaded: a numeric component and a prerelease of the bundled triple.
        f.bundled_version = "1.10.0";
        f.reported_version = "1.9.0";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::RestartNow);
        f.bundled_version = "1.4.1";
        f.reported_version = "1.4.1-beta.2";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::RestartNow);
    }
    SECTION("versions of equal precedence are no mismatch") {
        f.link = PluginLinkCheck::Current;
        f.reported_version = "v1.2.0+g0f1e2d3";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::Nothing);
        // A re-pointed link still needs its restart.
        f.link = PluginLinkCheck::Relinked;
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::RestartNow);
    }
    SECTION("an unparseable running version is reloaded, as any other mismatch") {
        f.link = PluginLinkCheck::Current;
        f.reported_version = "main";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::RestartNow);
    }
    SECTION("a remote Moonraker's mismatch is only reported, whatever the link") {
        f.local = false;
        f.link = PluginLinkCheck::Relinked;
        f.reported_version = "1.1.0";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::ReportOnly);
        f.reported_version = "1.2.0";
        CHECK(decide_plugin_self_heal(f) == PluginSelfHealStep::Nothing);
    }
}

TEST_CASE("remember_plugin_self_heal: what the startup check keeps for the next start",
          "[plugin_installer]") {
    PluginSelfHealFacts f;
    f.local = true;
    f.bundled_version = "1.2.0";
    f.reported_version = "1.1.0";
    f.plugin_file = "/opt/helixscreen/moonraker-plugin/helix_print.py";

    SECTION("a finished restart for a mismatch keeps the pair it was for, and the process") {
        f.link = PluginLinkCheck::Current;
        f.moonraker_process = "boot/3011@9000";
        const auto m = remember_plugin_self_heal(f, true);
        CHECK(m.restarted_for_bundled == "1.2.0");
        CHECK(m.restarted_for_reported == "1.1.0");
        CHECK(m.restarted_moonraker == "boot/3011@9000");
        CHECK(m.relinked_for.empty());
    }
    SECTION("a finished restart for a re-pointed link keeps the file") {
        f.link = PluginLinkCheck::Relinked;
        f.reported_version = "";
        const auto m = remember_plugin_self_heal(f, true);
        CHECK(m.relinked_for == f.plugin_file);
        CHECK(m.restarted_for_bundled.empty());
    }
    SECTION("a restart that has not finished keeps nothing it was for") {
        f.link = PluginLinkCheck::Relinked;
        CHECK(remember_plugin_self_heal(f, false) == PluginSelfHealMemory{});
    }
    SECTION("a link found current forgets the file; agreeing versions forget the pair") {
        f.link = PluginLinkCheck::Current;
        f.reported_version = "1.2.0";
        f.memory = {"1.2.0", "1.1.0", f.plugin_file, "boot/3011@9000"};
        const auto m = remember_plugin_self_heal(f, false);
        CHECK(m == PluginSelfHealMemory{});
    }
    SECTION("giving up keeps what the restart was for") {
        f.link = PluginLinkCheck::Relinked;
        f.memory.relinked_for = f.plugin_file;
        const auto m = remember_plugin_self_heal(f, false);
        CHECK(m.relinked_for == f.plugin_file);
    }
    SECTION("a failed check forgets nothing about the link") {
        f.link = PluginLinkCheck::Failed;
        f.memory.relinked_for = f.plugin_file;
        CHECK(remember_plugin_self_heal(f, false).relinked_for == f.plugin_file);
    }
}

TEST_CASE("the remote install command runs one release's wrapper with sh, pinned to it",
          "[plugin_installer]") {
    const std::string cmd = plugin_remote_install_command("v1.1.0-beta.10");

    CHECK(cmd == "curl -fsSL https://raw.githubusercontent.com/prestonbrown/helixscreen/"
                 "v1.1.0-beta.10/moonraker-plugin/remote-install.sh | sh -s -- v1.1.0-beta.10");
    CHECK(cmd.find("bash") == std::string::npos);
    CHECK(cmd.find("/main/") == std::string::npos);
}

// ============================================================================
// Test: Preference Management
// ============================================================================

// Note: Preference tests are integration tests that require a Config singleton.
// Since Config is typically initialized once at startup, these tests verify
// the logic but may need to be run in isolation or with a test config setup.

TEST_CASE("HelixPluginInstaller preferences logic", "[plugin_installer][preferences]") {
    SECTION("should_prompt_install requires beta features and a completed wizard") {
        helix::HelixPluginInstaller installer;
        helix::Config* config = helix::Config::get_instance();
        const bool result = installer.should_prompt_install();

        // Whatever this environment's config happens to say, a true answer
        // implies both gates were open.
        if (result) {
            CHECK(config->is_beta_features_enabled());
            CHECK_FALSE(config->is_wizard_required());
        }
        // Contrapositive, so the false branch is not a free pass either.
        if (!config->is_beta_features_enabled() || config->is_wizard_required()) {
            CHECK_FALSE(result);
        }
    }
}

// ============================================================================
// Test: Install Script Path Resolution
// ============================================================================

TEST_CASE("HelixPluginInstaller script path", "[plugin_installer]") {
    SandboxedInstaller sandbox;

    SECTION("an empty search root resolves to nothing") {
        CHECK(sandbox.installer.get_install_script_path().empty());
        // Path resolution is a pure query - it must not move the state machine.
        CHECK(sandbox.installer.get_state() == helix::PluginInstallState::IDLE);
    }

    SECTION("a script under the search root is the one resolved") {
        sandbox.write_script("exit 0");
        CHECK(sandbox.installer.get_install_script_path() ==
              std::filesystem::canonical(sandbox.script_path()).string());
    }

    SECTION("a symlink named install.sh that points at another file is refused") {
        const std::string other = sandbox.root + "/payload.sh";
        std::ofstream(other) << "#!/bin/sh\nexit 0\n";
        std::filesystem::create_symlink(other, sandbox.script_path());
        CHECK(sandbox.installer.get_install_script_path().empty());
    }
}

TEST_CASE("HelixPluginInstaller finds install.sh in the install tree it runs from",
          "[plugin_installer][install_root]") {
    using helix::HelixPluginInstallerTestAccess;
    helix::test::InstallTreeFixture tree;
    helix::test::ScopedBoard u1(helix::board::Board::SnapmakerU1);
    helix::HelixPluginInstaller installer;

    SECTION("a PAXX package launched through its bind mount over /usr/bin/gui") {
        const auto gui = tree.make_paxx_bind_mount("1.1.0");
        HelixPluginInstallerTestAccess::set_running_exe(installer, gui.string(), tree.root);
        // Not canonicalized: install.sh links the plugin by the path it is run
        // from, and the path through latest survives a package upgrade.
        CHECK(installer.get_install_script_path() ==
              tree.root + "/oem/apps/helixscreen/latest/moonraker-plugin/install.sh");
        // The firmware owns this install: Moonraker cannot read the package and its
        // components directory is reset at boot, so install.sh is never run (#2136).
        CHECK(installer.firmware_owns_plugin());
        const auto result = installer.install_local_sync();
        CHECK_FALSE(result.success);
        CHECK(result.message.find("firmware") != std::string::npos);
    }

    SECTION("our own install, launched by its path") {
        const auto ours = tree.make_tree("userdata/helixscreen");
        HelixPluginInstallerTestAccess::set_running_exe(installer, ours.string(), tree.root);
        CHECK_FALSE(installer.firmware_owns_plugin());
        CHECK(installer.get_install_script_path() ==
              std::filesystem::canonical(tree.root +
                                         "/userdata/helixscreen/moonraker-plugin/install.sh")
                  .string());
    }
}

// ============================================================================
// Test: Install State Machine
// ============================================================================

TEST_CASE("HelixPluginInstaller state", "[plugin_installer]") {
    SECTION("initial state is IDLE") {
        helix::HelixPluginInstaller installer;
        REQUIRE(installer.get_state() == helix::PluginInstallState::IDLE);
    }

    SECTION("is_installing returns false when IDLE") {
        helix::HelixPluginInstaller installer;
        REQUIRE(installer.is_installing() == false);
    }

    SECTION("state accessors are consistent") {
        helix::HelixPluginInstaller installer;

        // IDLE state
        REQUIRE(installer.get_state() == helix::PluginInstallState::IDLE);
        REQUIRE(installer.is_installing() == false);
    }
}

// ============================================================================
// Test: install_local_sync() Error Paths
// ============================================================================

TEST_CASE("HelixPluginInstaller install_local_sync error handling", "[plugin_installer]") {
    SECTION("install_local_sync fails when not connected to local Moonraker") {
        helix::HelixPluginInstaller installer;

        // Set to remote URL
        installer.set_url_source([] { return std::string("ws://192.168.1.100:7125/websocket"); });

        const auto result = installer.install_local_sync();

        REQUIRE(result.success == false);
        REQUIRE(result.message.find("local Moonraker") != std::string::npos);
        // State should remain IDLE since install never started
        REQUIRE(installer.get_state() == helix::PluginInstallState::IDLE);
    }

    SECTION("install_local_sync fails when no URL is set") {
        helix::HelixPluginInstaller installer;
        // No URL set - should fail with "local Moonraker" message

        const auto result = installer.install_local_sync();

        REQUIRE(result.success == false);
    }
}

TEST_CASE("HelixPluginInstaller install_local_sync runs the script it finds",
          "[plugin_installer]") {
    SandboxedInstaller sandbox;
    auto& installer = sandbox.installer;

    SECTION("no script: fails without starting") {
        const auto result = installer.install_local_sync();
        CHECK_FALSE(result.success);
        CHECK(result.message.find("not found") != std::string::npos);
        CHECK(installer.get_state() == helix::PluginInstallState::IDLE);
        CHECK(sandbox.script_args().empty());
    }

    SECTION("exit 0: succeeds, and the script was asked to install without restarting") {
        sandbox.write_script("exit 0");
        const auto result = installer.install_local_sync();
        CHECK(result.success);
        CHECK(installer.get_state() == helix::PluginInstallState::SUCCESS);
        CHECK(sandbox.script_args() == "--no-restart --auto ");
        // The script restarts nothing, so the result must not say Moonraker is restarting.
        CHECK(result.message.find("restarting") == std::string::npos);
    }

    SECTION("non-zero exit: fails") {
        sandbox.write_script("echo 'moonraker.conf not writable'\nexit 1");
        const auto result = installer.install_local_sync();
        CHECK_FALSE(result.success);
        CHECK(result.message.find("failed") != std::string::npos);
        CHECK(installer.get_state() == helix::PluginInstallState::FAILED);
    }

    SECTION("the read-only exit names its cause, not the generic failure") {
        sandbox.write_script("exit 1");
        const auto generic = installer.install_local_sync();
        sandbox.write_script("echo 'Cannot write to components directory'\nexit 5");
        const auto result = installer.install_local_sync();
        CHECK_FALSE(result.success);
        CHECK(installer.get_state() == helix::PluginInstallState::FAILED);
        CHECK(result.message != generic.message);
    }

    SECTION("a script that outlives the timeout is killed and reported as timed out") {
        HelixPluginInstallerTestAccess::set_script_timeout_seconds(installer, 1);
        sandbox.write_script("exec sleep 30");
        const auto started = std::chrono::steady_clock::now();
        const auto result = installer.install_local_sync();
        const auto waited = std::chrono::steady_clock::now() - started;
        CHECK_FALSE(result.success);
        CHECK(result.message.find("timed out") != std::string::npos);
        CHECK(installer.get_state() == helix::PluginInstallState::FAILED);
        CHECK(waited < std::chrono::seconds(10));
    }
}

TEST_CASE("restart_moonraker_for_plugin reads install.sh --restart-moonraker's exit",
          "[plugin_installer]") {
    using Outcome = helix::PluginRestartOutcome;
    SandboxedInstaller sandbox;
    const std::string script = sandbox.script_path();

    SECTION("the script is asked to restart, with no --no-restart") {
        sandbox.write_script("exit 0");
        CHECK(helix::restart_moonraker_for_plugin(script, 10) == Outcome::Restarted);
        CHECK(sandbox.script_args() == "--restart-moonraker ");
    }
    SECTION("Moonraker restarted but still runs the old plugin") {
        sandbox.write_script("exit 3");
        CHECK(helix::restart_moonraker_for_plugin(script, 10) == Outcome::NeedsManual);
    }
    SECTION("Moonraker refused the restart") {
        sandbox.write_script("exit 9");
        CHECK(helix::restart_moonraker_for_plugin(script, 10) == Outcome::Refused);
    }
    SECTION("Moonraker names no service of its own") {
        sandbox.write_script("exit 8");
        CHECK(helix::restart_moonraker_for_plugin(script, 10) == Outcome::NoService);
    }
    SECTION("a print holds it off") {
        sandbox.write_script("exit 4");
        CHECK(helix::restart_moonraker_for_plugin(script, 10) == Outcome::HeldForPrint);
    }
    SECTION("the print state could not be read") {
        sandbox.write_script("exit 6");
        CHECK(helix::restart_moonraker_for_plugin(script, 10) == Outcome::JobUnknown);
    }
    SECTION("Moonraker does not answer") {
        sandbox.write_script("exit 7");
        CHECK(helix::restart_moonraker_for_plugin(script, 10) == Outcome::NotAnswering);
    }
    SECTION("any other exit is a failure") {
        sandbox.write_script("exit 1");
        CHECK(helix::restart_moonraker_for_plugin(script, 10) == Outcome::Failed);
        sandbox.write_script("exit 5");
        CHECK(helix::restart_moonraker_for_plugin(script, 10) == Outcome::Failed);
    }
    SECTION("no script") {
        CHECK(helix::restart_moonraker_for_plugin("", 10) == Outcome::Failed);
        CHECK(helix::restart_moonraker_for_plugin(script, 10) == Outcome::Failed);
    }
    SECTION("a script that outlives the timeout timed out") {
        sandbox.write_script("exec sleep 30");
        CHECK(helix::restart_moonraker_for_plugin(script, 1) == Outcome::TimedOut);
    }
    SECTION("a script that ignores SIGTERM is still killed, with all it started") {
        const std::string pid_file = sandbox.root + "/child";
        sandbox.write_script("trap '' TERM\nsleep 30 &\necho $! > '" + pid_file +
                             "'\nwhile :; do sleep 1; done");
        const auto started = std::chrono::steady_clock::now();
        CHECK(helix::restart_moonraker_for_plugin(script, 1) == Outcome::TimedOut);
        CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(10));
        std::string child;
        std::ifstream(pid_file) >> child;
        REQUIRE_FALSE(child.empty());
        // A dead process reads as no command line, reaped or not.
        std::string command = "sleep";
        for (int i = 0; i < 100 && !command.empty(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            command.clear();
            std::ifstream("/proc/" + child + "/cmdline") >> command;
        }
        CHECK(command.empty());
    }
    SECTION("an inherited HELIX_JOB_STATE never reaches the script, which asks Moonraker") {
        helix::ScopedEnv inherited("HELIX_JOB_STATE", "idle");
        sandbox.write_script("[ -z \"${HELIX_JOB_STATE+set}\" ] && exit 0\nexit 5");
        CHECK(helix::restart_moonraker_for_plugin(script, 10) == Outcome::Restarted);
    }
}

TEST_CASE("plugin_restart_finished: only a restart that happened is not repeated for the same "
          "versions",
          "[plugin_installer][2090][2252]") {
    using Outcome = helix::PluginRestartOutcome;
    const std::string before = "boot/273@100";
    const std::string after = "boot/3011@9000";
    CHECK(helix::plugin_restart_finished(Outcome::Restarted, true, before, after));
    CHECK(helix::plugin_restart_finished(Outcome::Restarted, false, before, before));
    // A new process ran the old plugin: asking again would only restart it again.
    CHECK(helix::plugin_restart_finished(Outcome::NeedsManual, true, before, after));
    // The same process never read the new file: an in-place restart, or a service
    // restart Moonraker accepted and never carried out (#2252).
    CHECK_FALSE(helix::plugin_restart_finished(Outcome::NeedsManual, true, before, before));
    // Neither process known: the script's word is taken.
    CHECK(helix::plugin_restart_finished(Outcome::NeedsManual, true, "", ""));
    // With no plugin loaded, a restart that did not load one is tried again.
    CHECK_FALSE(helix::plugin_restart_finished(Outcome::NeedsManual, false, before, after));
    for (const bool loaded : {true, false}) {
        // Moonraker never went down: nothing restarted (#2090).
        CHECK_FALSE(helix::plugin_restart_finished(Outcome::NoService, loaded, before, after));
        CHECK_FALSE(helix::plugin_restart_finished(Outcome::Refused, loaded, before, after));
        CHECK_FALSE(helix::plugin_restart_finished(Outcome::HeldForPrint, loaded, before, after));
        CHECK_FALSE(helix::plugin_restart_finished(Outcome::JobUnknown, loaded, before, after));
        CHECK_FALSE(helix::plugin_restart_finished(Outcome::NotAnswering, loaded, before, after));
        CHECK_FALSE(helix::plugin_restart_finished(Outcome::TimedOut, loaded, before, after));
        CHECK_FALSE(helix::plugin_restart_finished(Outcome::Failed, loaded, before, after));
    }
}

TEST_CASE("moonraker_process_identity names each Moonraker process by pid and start time "
          "under the boot id",
          "[plugin_installer][2252]") {
    struct ProcTree {
        std::string root = helix::test::unique_temp_dir("moonraker_identity");
        ~ProcTree() {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }
        std::string path() const {
            return root;
        }
        std::string file(const std::string& rel) const {
            return root + "/" + rel;
        }
    } proc;
    const auto write = [&proc](const std::string& rel, const std::string& text) {
        std::filesystem::create_directories(std::filesystem::path(proc.file(rel)).parent_path());
        std::ofstream(proc.file(rel), std::ios::binary) << text;
    };
    const auto stat_line = [](const char* pid, const char* comm, const char* start) {
        return std::string(pid) + " (" + comm + ") S 1 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 " +
               start + " 1000 500";
    };
    write("sys/kernel/random/boot_id", "b00t\n");
    using namespace std::string_literals;
    write("273/cmdline", "/home/pi/moonraker-env/bin/python\0/home/pi/moonraker/moonraker/"
                         "moonraker.py\0-d\0/home/pi/printer_data\0"s);
    write("273/stat", stat_line("273", "python", "100"));
    write("2876/cmdline", "python\0/home/pi/klipper/klippy/klippy.py\0"s);
    write("2876/stat", stat_line("2876", "python", "500"));
    // Companions named after Moonraker are not it.
    write("3100/cmdline", "/home/pi/moonraker-obico-env/bin/python3\0-m\0moonraker_obico.app\0"
                          "-c\0/home/pi/printer_data/config/moonraker-obico.cfg\0"s);
    write("3100/stat", stat_line("3100", "python3", "600"));
    write("3200/cmdline", "/home/pi/moonraker-telegram-bot-env/bin/python\0/home/pi/"
                          "moonraker-telegram-bot/bot/main.py\0-c\0/home/pi/printer_data/"
                          "config/telegram.conf\0"s);
    write("3200/stat", stat_line("3200", "python", "700"));

    CHECK(helix::moonraker_process_identity(proc.path()) == "b00t/273@100");

    // The same pid started again is another process.
    write("273/stat", stat_line("273", "python", "200"));
    CHECK(helix::moonraker_process_identity(proc.path()) == "b00t/273@200");

    // No Moonraker running: nothing to name.
    std::filesystem::remove_all(proc.file("273"));
    CHECK(helix::moonraker_process_identity(proc.path()).empty());
}

// ============================================================================
// Test: uninstall_local() Error Paths
// ============================================================================

TEST_CASE("HelixPluginInstaller uninstall_local error handling", "[plugin_installer]") {
    using Outcome = helix::UninstallOutcome;

    SECTION("uninstall_local fails when not connected to local Moonraker") {
        helix::HelixPluginInstaller installer;

        // Set to remote URL
        installer.set_url_source([] { return std::string("ws://192.168.1.100:7125/websocket"); });

        bool callback_called = false;
        Outcome callback_outcome = Outcome::SUCCESS;
        std::string callback_message;

        installer.uninstall_local([&](Outcome outcome, const std::string& msg) {
            callback_called = true;
            callback_outcome = outcome;
            callback_message = msg;
        });

        REQUIRE(callback_called);
        REQUIRE(callback_outcome == Outcome::FAILED);
        REQUIRE(callback_message.find("local Moonraker") != std::string::npos);
        // State should remain IDLE since uninstall never started
        REQUIRE(installer.get_state() == helix::PluginInstallState::IDLE);
    }

    SECTION("uninstall_local fails when no URL is set") {
        helix::HelixPluginInstaller installer;
        // No URL set - should fail with "local Moonraker" message

        bool callback_called = false;
        Outcome callback_outcome = Outcome::SUCCESS;

        installer.uninstall_local([&](Outcome outcome, const std::string&) {
            callback_called = true;
            callback_outcome = outcome;
        });

        REQUIRE(callback_called);
        REQUIRE(callback_outcome == Outcome::FAILED);
    }

    SECTION("uninstall_local handles nullptr callback safely") {
        helix::HelixPluginInstaller installer;
        installer.set_url_source([] { return std::string("ws://192.168.1.100:7125/websocket"); });

        // Should not crash with nullptr callback
        installer.uninstall_local(nullptr);

        // State should remain IDLE (uninstall didn't start due to remote URL)
        REQUIRE(installer.get_state() == helix::PluginInstallState::IDLE);
    }
}

TEST_CASE("HelixPluginInstaller uninstall_local runs the script it finds", "[plugin_installer]") {
    using Outcome = helix::UninstallOutcome;
    SandboxedInstaller sandbox;
    auto& installer = sandbox.installer;

    bool called = false;
    Outcome outcome = Outcome::SUCCESS;
    std::string message;
    auto record = [&](Outcome o, const std::string& m) {
        called = true;
        outcome = o;
        message = m;
    };

    SECTION("no script: fails without starting") {
        installer.uninstall_local(record);
        REQUIRE(called);
        CHECK(outcome == Outcome::FAILED);
        CHECK(message.find("not found") != std::string::npos);
        CHECK(installer.get_state() == helix::PluginInstallState::IDLE);
    }

    SECTION("exit 0: succeeds, and the script was asked to uninstall without restarting") {
        sandbox.write_script("exit 0");
        installer.uninstall_local(record);
        REQUIRE(called);
        CHECK(outcome == Outcome::SUCCESS);
        CHECK(sandbox.script_args() == "--no-restart --uninstall-auto ");
    }

    SECTION("exit 2: the plugin is gone but a config file needs attention") {
        sandbox.write_script("exit 2");
        installer.uninstall_local(record);
        REQUIRE(called);
        CHECK(outcome == Outcome::NEEDS_ATTENTION);
        CHECK(installer.get_state() == helix::PluginInstallState::NEEDS_ATTENTION);
    }

    SECTION("a script that outlives the timeout is reported as timed out") {
        HelixPluginInstallerTestAccess::set_script_timeout_seconds(installer, 1);
        sandbox.write_script("exec sleep 30");
        installer.uninstall_local(record);
        REQUIRE(called);
        CHECK(outcome == Outcome::FAILED);
        CHECK(message.find("timed out") != std::string::npos);
    }
}

TEST_CASE("script_output_lines strips install.sh color codes and blank lines",
          "[plugin_installer]") {
    const std::string out =
        "\033[0;32m[INFO]\033[0m HelixPrint Auto-Install Mode\n"
        "\n"
        "\033[0;31m[ERROR]\033[0m Could not auto-detect Moonraker installation.\n"
        "trailing without newline";
    const auto lines = helix::script_output_lines(out);
    REQUIRE(lines.size() == 3);
    CHECK(lines[0] == "[INFO] HelixPrint Auto-Install Mode");
    CHECK(lines[1] == "[ERROR] Could not auto-detect Moonraker installation.");
    CHECK(lines[2] == "trailing without newline");
}

TEST_CASE("decide_plugin_turn keeps a plugin action off a print and what follows it",
          "[plugin_installer]") {
    using helix::decide_plugin_turn;
    using Step = helix::PluginTurnStep;

    // wanted, job_holds, waited_for_job, {modal_up, print_status_open}
    CHECK(decide_plugin_turn(false, false, false, {false, false}) == Step::Stop);
    CHECK(decide_plugin_turn(false, true, true, {true, true}) == Step::Stop);
    CHECK(decide_plugin_turn(true, true, false, {false, false}) == Step::WaitForJob);
    CHECK(decide_plugin_turn(true, true, true, {true, true}) == Step::WaitForJob);
    // The first look after a job lets go waits for its completion flow.
    CHECK(decide_plugin_turn(true, false, true, {false, false}) == Step::WaitForScreen);
    CHECK(decide_plugin_turn(true, false, false, {true, false}) == Step::WaitForScreen);
    CHECK(decide_plugin_turn(true, false, false, {false, true}) == Step::WaitForScreen);
    CHECK(decide_plugin_turn(true, false, false, {false, false}) == Step::Go);
}

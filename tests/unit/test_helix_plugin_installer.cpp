// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// HelixPluginInstaller: locality, the script it finds, and the commands it hands out. install.sh
// here is always a stub in a temp dir (SandboxedInstaller), never the repository's script.

#include "../../include/config.h"
#include "../../include/helix_plugin_installer.h"
#include "../../include/helix_version.h"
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
#include <utility>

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

/// A local install run to its end on the calling thread: the three steps as a
/// caller that may block chains them.
HelixPluginInstaller::SyncInstallResult install_to_completion(HelixPluginInstaller& installer) {
    const auto job = installer.begin_local_install();
    return installer.finish_local_install(job, HelixPluginInstaller::run_local_install(job));
}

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

    live = "wss://localhost:7125/websocket";
    CHECK(installer.is_local_moonraker());

    // TEST-NET-3 (RFC 5737) is on no local interface, so it stays remote on any machine.
    live = "ws://203.0.113.7:7125/websocket";
    CHECK_FALSE(installer.is_local_moonraker());

    // No URL at all is not evidence of locality: auto-install must not fire.
    live = "";
    CHECK_FALSE(installer.is_local_moonraker());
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

TEST_CASE("the remote install command fetches the wrapper of this app's release",
          "[plugin_installer]") {
    // A release's wrapper comes from the release CDN, main's from GitHub.
    const std::pair<const char*, const char*> rows[] = {
        {"v1.1.0-beta.10", "curl -fsSL https://releases.helixscreen.org/plugin/remote-install.sh"
                           " | sh -s -- v1.1.0-beta.10"},
        {"main", "curl -fsSL https://raw.githubusercontent.com/prestonbrown/helixscreen/main/"
                 "moonraker-plugin/remote-install.sh | sh -s -- main"},
    };
    for (const auto& [ref, command] : rows) {
        CAPTURE(ref);
        CHECK(plugin_remote_install_command(ref) == command);
    }
    CHECK(HelixPluginInstaller().get_remote_install_command() ==
          plugin_remote_install_command(plugin_release_ref(helix_version())));
}

TEST_CASE("decide_plugin_prompt_snooze survives a clock it cannot trust", "[plugin_installer]") {
    constexpr int64_t kDay = 24 * 60 * 60;
    constexpr int64_t kReal = 1800000000;
    constexpr int64_t kEpochBoot = 30;
    constexpr int64_t kTrustFloor = 1577836800;

    SECTION("never snoozed opens on any clock") {
        CHECK(decide_plugin_prompt_snooze({}, kEpochBoot, true).open);
        CHECK(decide_plugin_prompt_snooze({}, kReal, true).open);
    }
    SECTION("seven measured days, to the second") {
        const PluginPromptSnooze snooze = plugin_prompt_snooze_at(kReal);
        CHECK(snooze.snoozed_at_s == kReal);
        CHECK_FALSE(decide_plugin_prompt_snooze(snooze, kReal + 7 * kDay - 1, true).open);
        CHECK(decide_plugin_prompt_snooze(snooze, kReal + 7 * kDay, true).open);
    }
    SECTION("the trust floor is the first trusted second") {
        CHECK(plugin_prompt_snooze_at(kTrustFloor - 1).snoozed_at_s == kPluginPromptStampUnknown);
        CHECK(plugin_prompt_snooze_at(kTrustFloor).snoozed_at_s == kTrustFloor);
    }
    SECTION("dismissed at the epoch: the first trusted reading starts the seven days") {
        const PluginPromptSnooze snooze = plugin_prompt_snooze_at(kEpochBoot);
        const PluginPromptSnoozeTurn turn = decide_plugin_prompt_snooze(snooze, kReal, true);
        CHECK_FALSE(turn.open);
        CHECK(turn.snooze.snoozed_at_s == kReal);
        CHECK_FALSE(decide_plugin_prompt_snooze(turn.snooze, kReal + 6 * kDay, true).open);
        CHECK(decide_plugin_prompt_snooze(turn.snooze, kReal + 7 * kDay, true).open);
    }
    SECTION("no clock ever: closed for six starts, open on the seventh and until answered") {
        PluginPromptSnooze snooze = plugin_prompt_snooze_at(kEpochBoot);
        for (int start = 1; start < kPluginPromptMaxUnmeasuredStarts; ++start) {
            const PluginPromptSnoozeTurn turn =
                decide_plugin_prompt_snooze(snooze, kEpochBoot, true);
            CHECK_FALSE(turn.open);
            snooze = turn.snooze;
        }
        const PluginPromptSnoozeTurn last = decide_plugin_prompt_snooze(snooze, kEpochBoot, true);
        CHECK(last.open);
        CHECK(decide_plugin_prompt_snooze(last.snooze, kEpochBoot, true).open);
    }
    SECTION("a trusted stamp survives an epoch boot, and NTP then measures it") {
        const PluginPromptSnooze snooze = plugin_prompt_snooze_at(kReal);
        const PluginPromptSnoozeTurn boot = decide_plugin_prompt_snooze(snooze, kEpochBoot, true);
        CHECK_FALSE(boot.open);
        CHECK(boot.snooze.snoozed_at_s == kReal);
        CHECK_FALSE(decide_plugin_prompt_snooze(boot.snooze, kReal + kDay, false).open);
        CHECK(decide_plugin_prompt_snooze(boot.snooze, kReal + 7 * kDay, false).open);
    }
    SECTION("a stamp from a clock far ahead cannot lock the prompt out") {
        PluginPromptSnooze snooze = plugin_prompt_snooze_at(kReal + 3650 * kDay);
        PluginPromptSnoozeTurn turn{};
        for (int start = 0; start < kPluginPromptMaxUnmeasuredStarts; ++start) {
            CHECK_FALSE(turn.open);
            turn = decide_plugin_prompt_snooze(snooze, kReal, true);
            snooze = turn.snooze;
        }
        CHECK(turn.open);
    }
    SECTION("a re-check within one run is not another start") {
        const PluginPromptSnoozeTurn turn =
            decide_plugin_prompt_snooze(plugin_prompt_snooze_at(kEpochBoot), kEpochBoot, false);
        CHECK(turn.snooze.unmeasured_starts == 0);
    }
}

// Test: Install Script Path Resolution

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
    helix::test::InstallTreeFixture tree;
    helix::test::ScopedBoard u1(helix::board::Board::SnapmakerU1);
    helix::HelixPluginInstaller installer;
    const auto run_from = [&](const std::filesystem::path& exe) {
        installer.set_running_exe(exe.string(), tree.root);
    };

    SECTION("a PAXX package launched through its bind mount over /usr/bin/gui") {
        const auto gui = tree.make_paxx_bind_mount("1.1.0");
        run_from(gui);
        // Not canonicalized: install.sh links the plugin by the path it is run
        // from, and the path through latest survives a package upgrade.
        CHECK(installer.get_install_script_path() ==
              tree.root + "/oem/apps/helixscreen/latest/moonraker-plugin/install.sh");
        // The firmware owns this install: Moonraker cannot read the package and its
        // components directory is reset at boot, so install.sh is never run (#2136).
        CHECK(installer.firmware_owns_plugin());
        const auto result = install_to_completion(installer);
        CHECK_FALSE(result.success);
        CHECK(result.message.find("firmware") != std::string::npos);
    }

    SECTION("our own install, launched by its path") {
        const auto ours = tree.make_tree("userdata/helixscreen");
        run_from(ours);
        CHECK_FALSE(installer.firmware_owns_plugin());
        CHECK(installer.get_install_script_path() ==
              std::filesystem::canonical(tree.root +
                                         "/userdata/helixscreen/moonraker-plugin/install.sh")
                  .string());
    }
}

TEST_CASE("HelixPluginInstaller a local install runs the script it finds", "[plugin_installer]") {
    SandboxedInstaller sandbox;
    auto& installer = sandbox.installer;

    SECTION("a remote or unknown Moonraker is refused and nothing runs") {
        sandbox.write_script("exit 0");
        for (const char* url : {"ws://203.0.113.7:7125/websocket", ""}) {
            CAPTURE(url);
            installer.set_url_source([url] { return std::string(url); });
            const auto result = install_to_completion(installer);
            CHECK_FALSE(result.success);
            CHECK(result.message.find("local Moonraker") != std::string::npos);
            CHECK(installer.get_state() == helix::PluginInstallState::IDLE);
        }
        CHECK(sandbox.script_args().empty());
    }

    SECTION("no script: fails without starting") {
        const auto result = install_to_completion(installer);
        CHECK_FALSE(result.success);
        CHECK(result.message.find("not found") != std::string::npos);
        CHECK(installer.get_state() == helix::PluginInstallState::IDLE);
        CHECK(sandbox.script_args().empty());
    }

    SECTION("exit 0: succeeds, and the script was asked to install without restarting") {
        sandbox.write_script("exit 0");
        const auto result = install_to_completion(installer);
        CHECK(result.success);
        CHECK(installer.get_state() == helix::PluginInstallState::SUCCESS);
        CHECK(sandbox.script_args() == "--no-restart --auto ");
        // The script restarts nothing, so the result must not say Moonraker is restarting.
        CHECK(result.message.find("restarting") == std::string::npos);
    }

    SECTION("non-zero exit: fails") {
        sandbox.write_script("echo 'moonraker.conf not writable'\nexit 1");
        const auto result = install_to_completion(installer);
        CHECK_FALSE(result.success);
        CHECK(result.message.find("failed") != std::string::npos);
        CHECK(installer.get_state() == helix::PluginInstallState::FAILED);
    }

    SECTION("the read-only exit names its cause, not the generic failure") {
        sandbox.write_script("exit 1");
        const auto generic = install_to_completion(installer);
        sandbox.write_script("echo 'Cannot write to components directory'\nexit 5");
        const auto result = install_to_completion(installer);
        CHECK_FALSE(result.success);
        CHECK(installer.get_state() == helix::PluginInstallState::FAILED);
        CHECK(result.message != generic.message);
    }

    SECTION("a script that outlives the timeout is killed and reported as timed out") {
        sandbox.write_script_past_timeout();
        const auto started = std::chrono::steady_clock::now();
        const auto result = install_to_completion(installer);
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

    SECTION("each exit code is its own outcome") {
        const std::pair<int, Outcome> rows[] = {
            {0, Outcome::Restarted},
            {3, Outcome::NeedsManual}, // restarted, still runs the old
                                       // plugin
            {9, Outcome::Refused},
            {8, Outcome::NoService}, // Moonraker names no service of
                                     // its own
            {4, Outcome::HeldForPrint},
            {6, Outcome::JobUnknown},
            {7, Outcome::NotAnswering},
            {1, Outcome::Failed},
            {5, Outcome::Failed},
        };
        for (const auto& [code, outcome] : rows) {
            CAPTURE(code);
            sandbox.write_script("exit " + std::to_string(code));
            CHECK(helix::restart_moonraker_for_plugin(script, 10) == outcome);
        }
        // Asked to restart, with no --no-restart.
        CHECK(sandbox.script_args() == "--restart-moonraker ");
    }
    SECTION("no script") {
        CHECK(helix::restart_moonraker_for_plugin("", 10) == Outcome::Failed);
        CHECK(helix::restart_moonraker_for_plugin(script, 10) == Outcome::Failed);
    }
    SECTION("a script that outlives the timeout timed out") {
        sandbox.write_script("exec sleep 30");
        CHECK(helix::restart_moonraker_for_plugin(script, 1) == Outcome::TimedOut);
    }
    SECTION("a script that ignores SIGTERM is still killed so the call returns") {
        sandbox.write_script("trap '' TERM\nwhile :; do sleep 1; done");
        const auto started = std::chrono::steady_clock::now();
        CHECK(helix::restart_moonraker_for_plugin(script, 1) == Outcome::TimedOut);
        CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(10));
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
    helix::test::ScopedTempDir proc("moonraker_identity");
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

// Test: uninstall_local() Error Paths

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

    SECTION("a remote or unknown Moonraker is refused and nothing runs") {
        sandbox.write_script("exit 0");
        for (const char* url : {"ws://203.0.113.7:7125/websocket", ""}) {
            CAPTURE(url);
            installer.set_url_source([url] { return std::string(url); });
            called = false;
            installer.uninstall_local(record);
            REQUIRE(called);
            CHECK(outcome == Outcome::FAILED);
            CHECK(message.find("local Moonraker") != std::string::npos);
            CHECK(installer.get_state() == helix::PluginInstallState::IDLE);
        }
        installer.uninstall_local(nullptr); // no callback is safe
        CHECK(sandbox.script_args().empty());
    }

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
        sandbox.write_script_past_timeout();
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

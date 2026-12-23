// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_button.h"
#include "ui_overlay_timelapse_install.h"
#include "ui_overlay_timelapse_settings.h"
#include "ui_timelapse_macro_card.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/label_fits.h"
#include "../test_helpers/unique_temp_dir.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "macro_manager.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_config_manager.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

// has_timelapse_section

TEST_CASE("has_timelapse_section finds a live [timelapse] header and nothing else",
          "[timelapse][config]") {
    const struct {
        const char* config;
        bool found;
    } cases[] = {
        {"[printer]\nkinematics: corexy\n\n[timelapse]\n\n[update_manager]\n", true},
        {"[timelapse]\nsome_option: value\n", true}, // first line
        {"[printer]\n[timelapse]", true},            // last line, no newline
        {"[printer]\n  [timelapse]\n", true},        // indented
        {"[printer]\n\t[timelapse]\n", true},        // tab-indented
        {"[printer]\n[timelapse]   \n", true},       // trailing spaces
        {"[printer]\r\n[timelapse]\r\n", true},      // CRLF
        {"", false},
        {"[printer]\nkinematics: corexy\n\n[heater_bed]\n", false},
        {"[printer]\n# [timelapse]\n[heater_bed]\n", false},
        {"[printer]\n  # [timelapse]\n[heater_bed]\n", false},
        {"[printer]\n[timelapse_settings]\n[heater_bed]\n", false},
        {"[printer]\n[update_manager timelapse]\ntype: git_repo\n", false},
    };
    for (const auto& c : cases) {
        INFO(c.config);
        CHECK(TimelapseInstallOverlay::has_timelapse_section(c.config) == c.found);
    }
}

TEST_CASE("add_timelapse_sections writes both sections and pins snapshoturl only when given",
          "[timelapse][config_manager]") {
    const auto unpinned = helix::add_timelapse_sections("", "");
    REQUIRE(helix::MoonrakerConfigManager::has_section(unpinned, "timelapse"));
    REQUIRE(helix::MoonrakerConfigManager::has_section(unpinned, "update_manager timelapse"));
    CHECK(unpinned.find("type: git_repo") != std::string::npos);
    CHECK(unpinned.find("path: ~/moonraker-timelapse") != std::string::npos);
    CHECK(unpinned.find("snapshoturl") == std::string::npos);

    const std::string pin = "http://127.0.0.1:4408/webcam/?action=snapshot";
    const auto result = helix::add_timelapse_sections("", pin);
    const auto section = result.find("[timelapse]");
    // The uninstaller removes the marker and the line after it.
    const auto key =
        result.find("# helixscreen: on-printer snapshot for timelapse\nsnapshoturl: " + pin);
    const auto next = result.find("[update_manager timelapse]");
    REQUIRE(section != std::string::npos);
    REQUIRE(key != std::string::npos);
    CHECK(section < key);
    CHECK(key < next);
}

namespace {
/// A host where only @p serving answer with an image; records what was asked.
struct FakeHost {
    std::vector<std::string> serving;
    std::vector<std::string> asked;
    std::function<bool(const std::string&)> probe() {
        return [this](const std::string& url) {
            asked.push_back(url);
            return std::find(serving.begin(), serving.end(), url) != serving.end();
        };
    }
};
} // namespace

TEST_CASE("timelapse_snapshot_pin", "[timelapse][config_manager]") {
    const std::string rel = "/webcam/?action=snapshot";
    FakeHost host;

    SECTION("a relative URL port 80 serves needs no pin") {
        host.serving = {"http://localhost" + rel, "http://127.0.0.1:4408" + rel};
        CHECK(helix::timelapse_snapshot_pin(rel, host.probe()).empty());
    }
    SECTION("a relative URL only the frontend port serves is pinned there") {
        host.serving = {"http://127.0.0.1:4408" + rel};
        CHECK(helix::timelapse_snapshot_pin(rel, host.probe()) == "http://127.0.0.1:4408" + rel);
    }
    SECTION("the second frontend port is tried after the first") {
        host.serving = {"http://127.0.0.1:4409" + rel};
        CHECK(helix::timelapse_snapshot_pin(rel, host.probe()) == "http://127.0.0.1:4409" + rel);
    }
    SECTION("nothing serving it leaves the URL alone") {
        CHECK(helix::timelapse_snapshot_pin(rel, host.probe()).empty());
    }
    SECTION("a URL a config value cannot carry whole is never pinned") {
        for (const std::string bad : {"/webcam/?action=snapshot#x", "/webcam/?a=1;b=2",
                                      "/web cam/?action=snapshot", "/webcam/\t?action=snapshot"}) {
            host.serving = {"http://127.0.0.1:4408" + bad};
            CHECK(helix::timelapse_snapshot_pin(bad, host.probe()).empty());
        }
    }
    SECTION("an absolute or empty URL is never probed") {
        CHECK(helix::timelapse_snapshot_pin("http://cam.local/snap", host.probe()).empty());
        CHECK(helix::timelapse_snapshot_pin("", host.probe()).empty());
        CHECK(host.asked.empty());
    }
}

// Screensaver

TEST_CASE_METHOD(LVGLUITestFixture, "a screensaver wake resumes the install wizard where it was",
                 "[timelapse][suspend]") {
    REQUIRE_FALSE(get_printer_state().has_webcam());
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    MoonrakerAPI api(client, get_printer_state());
    TimelapseInstallOverlay overlay(&api);
    overlay.init_subjects();
    overlay.register_callbacks();
    REQUIRE(overlay.create(test_screen()) != nullptr);
    lv_obj_t* ssh = lv_obj_find_by_name(overlay.get_panel(), "ssh_instructions_container");
    REQUIRE(ssh != nullptr);

    // The webcam and plugin replies land behind the screensaver and walk the
    // wizard on to its install step.
    overlay.on_activate();
    overlay.on_deactivate(DeactivateReason::Suspended);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE_FALSE(lv_obj_is_hidden(ssh));
    overlay.on_activate();
    CHECK_FALSE(lv_obj_is_hidden(ssh));

    // Leaving the overlay ends the run; opening it again starts over.
    overlay.on_deactivate(DeactivateReason::NavigateAway);
    overlay.on_activate();
    CHECK(lv_obj_is_hidden(ssh));
    overlay.on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

// Local install: runs, reopens, prints

namespace {
using helix::CommandResult;

constexpr const char* kWaitsForPrint =
    "Installing restarts Moonraker, so it waits until the print is finished or cancelled.";

/// LVGL, the global PrinterState the wizard reads a job and Moonraker's host from,
/// and a mock Moonraker whose plugin is absent, so an opened wizard reaches step 3.
struct LocalInstallFixture : public LVGLTestFixture {
    LocalInstallFixture() : client(MoonrakerClientMock::PrinterType::VORON_24) {
        const char* home = std::getenv("HOME");
        had_home_ = home != nullptr;
        saved_home_ = home ? home : "";
        std::filesystem::create_directories(home_dir_);
        setenv("HOME", home_dir_.c_str(), 1);
        // The lookup stays inside this dir, so the case reads the same under any
        // build layout and never reaches the repository's install.sh.
        std::filesystem::create_directories(script_root + "/moonraker-plugin");
        std::ofstream(script_root + "/moonraker-plugin/install.sh") << "#!/bin/sh\n";
        get_printer_state().init_subjects(false);
        get_printer_state().set_moonraker_is_remote(false);
        set_job_holds(false);
    }
    ~LocalInstallFixture() override {
        set_job_holds(false);
        get_printer_state().clear_moonraker_locality();
        if (had_home_) {
            setenv("HOME", saved_home_.c_str(), 1);
        } else {
            unsetenv("HOME");
        }
        std::error_code ec;
        std::filesystem::remove_all(home_dir_, ec);
        std::filesystem::remove_all(script_root, ec);
    }
    static void set_job_holds(bool holds) {
        lv_subject_set_int(get_printer_state().print_state().get_job_holds_machine_subject(),
                           holds ? 1 : 0);
    }
    static std::string status() {
        return lv_subject_get_string(lv_xml_get_subject(nullptr, "timelapse_install_status"));
    }
    static int card() {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "timelapse_install_card"));
    }
    static bool action_visible() {
        return lv_subject_get_int(
                   lv_xml_get_subject(nullptr, "timelapse_install_action_visible")) != 0;
    }
    /// Drain the UI queue until @p done holds, for up to five seconds.
    template <typename Pred> static bool settle_until(Pred done) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            helix::ui::UpdateQueue::instance().drain();
            if (done()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }

    MoonrakerClientMock client;
    std::string script_root = helix::test::unique_temp_dir("timelapse_install_script");

  private:
    bool had_home_ = false;
    std::string saved_home_;
    std::string home_dir_ = helix::test::unique_temp_dir("timelapse_home");
};

/// A runner whose every command blocks until released, then ends with @p exit_code;
/// a successful clone leaves a checkout at its destination.
struct GatedRunner {
    std::atomic<bool> released{false};
    std::atomic<int> calls{0};
    int exit_code = 0;

    helix::ProcessRunner runner() {
        return [this](const std::vector<std::string>& argv, int) {
            ++calls;
            while (!released.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            if (exit_code == 0 && std::find(argv.begin(), argv.end(), "clone") != argv.end()) {
                std::filesystem::create_directories(argv.back() + "/component");
                std::ofstream(argv.back() + "/component/timelapse.py") << "\n";
            }
            CommandResult done;
            done.started = true;
            done.exit_code = exit_code;
            return done;
        };
    }
};
} // namespace

TEST_CASE_METHOD(LocalInstallFixture,
                 "closing the wizard mid-install: a reopened run waits for it, then installs anew",
                 "[timelapse][local_install_ui]") {
    MoonrakerAPI api(client, get_printer_state());
    TimelapseInstallOverlay overlay(&api);
    overlay.init_subjects();
    GatedRunner gate;
    overlay.set_process_runner(gate.runner());
    overlay.set_plugin_script_root(script_root);

    overlay.on_activate();
    REQUIRE(settle_until([&] { return gate.calls.load() == 1; }));

    overlay.on_deactivate(DeactivateReason::NavigateAway);
    overlay.on_activate();
    REQUIRE(settle_until([&] { return status() == "An earlier install is still finishing..."; }));
    CHECK(action_visible());
    CHECK(gate.calls.load() == 1);

    // Only the reopened run's own install counts: the first run's result moves nothing.
    gate.released.store(true);
    REQUIRE(settle_until([&] { return gate.calls.load() > 1; }));
    overlay.on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    overlay.cleanup();
}

TEST_CASE_METHOD(LocalInstallFixture, "a print started during the install holds what comes next",
                 "[timelapse][local_install_ui]") {
    MoonrakerAPI api(client, get_printer_state());
    TimelapseInstallOverlay overlay(&api);
    overlay.init_subjects();
    GatedRunner gate;
    overlay.set_process_runner(gate.runner());
    overlay.set_plugin_script_root(script_root);
    overlay.on_activate();
    REQUIRE(settle_until([&] { return gate.calls.load() == 1; }));

    SECTION("configure waits, and Check Again keeps waiting while it prints") {
        set_job_holds(true);
        gate.released.store(true);
        REQUIRE(settle_until([&] { return status() == kWaitsForPrint; }));
        REQUIRE(action_visible());
        overlay.press_action();
        CHECK(status() == kWaitsForPrint);
    }
    SECTION("a Retry of a failed install waits too, and runs nothing") {
        gate.exit_code = 1;
        gate.released.store(true);
        REQUIRE(settle_until([&] { return action_visible(); }));
        const int calls = gate.calls.load();
        set_job_holds(true);
        overlay.press_action();
        CHECK(status() == kWaitsForPrint);
        CHECK(gate.calls.load() == calls);
    }
    overlay.on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    overlay.cleanup();
}

TEST_CASE_METHOD(LocalInstallFixture, "no HOME to clone under takes the SSH route",
                 "[timelapse][local_install_ui]") {
    MoonrakerAPI api(client, get_printer_state());
    TimelapseInstallOverlay overlay(&api);
    overlay.init_subjects();
    GatedRunner gate;
    gate.released.store(true);
    overlay.set_process_runner(gate.runner());
    overlay.set_plugin_script_root(script_root);

    SECTION("unset") {
        unsetenv("HOME");
    }
    SECTION("empty") {
        setenv("HOME", "", 1);
    }
    overlay.on_activate();
    REQUIRE(settle_until([&] { return card() == 1; })); // Card::Ssh
    CHECK(gate.calls.load() == 0);
    overlay.on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    overlay.cleanup();
}

// The timelapse macro card both screens share

namespace {
using MacroCard = helix::ui::TimelapseMacroCard::Card;

/// The git a checkout repair runs, as one string per command; answers
/// `git -C <repo> symbolic-ref -q HEAD` with `head_exit` and every other command
/// with success. While `held`, each command waits for release.
struct RepairRunner {
    std::mutex mu;
    std::vector<std::string> calls;
    int head_exit = 0;
    std::atomic<bool> held{false};

    helix::ProcessRunner runner() {
        return [this](const std::vector<std::string>& argv, int) {
            while (held.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            std::string cmd;
            for (const auto& a : argv) {
                cmd += (cmd.empty() ? "" : " ") + a;
            }
            CommandResult r;
            r.started = true;
            r.exit_code = cmd.find(" symbolic-ref ") != std::string::npos ? head_exit : 0;
            std::lock_guard<std::mutex> lock(mu);
            calls.push_back(cmd);
            return r;
        };
    }
    std::vector<std::string> recorded() {
        std::lock_guard<std::mutex> lock(mu);
        return calls;
    }
};

constexpr const char* kMacroPack = "# helix_macros v2.0.0\n[gcode_macro HELIX_READY]\ngcode:\n";

/// Klipper's objects: the helper macros and/or TIMELAPSE_TAKE_FRAME.
helix::PrinterDiscovery klipper_with(bool helix_macros, bool frame_macro) {
    json objects = json::array({"bed_mesh", "timelapse"});
    if (helix_macros) {
        for (const char* m : {"gcode_macro HELIX_READY", "gcode_macro HELIX_START_PRINT",
                              "gcode_macro HELIX_CLEAN_NOZZLE"}) {
            objects.push_back(m);
        }
    }
    if (frame_macro) {
        objects.push_back("gcode_macro TIMELAPSE_TAKE_FRAME");
    }
    helix::PrinterDiscovery d;
    d.parse_objects(objects);
    return d;
}

/// LocalInstallFixture plus a mock Moonraker whose config root holds helix_macros.cfg.
struct MacroCardFixture : public LocalInstallFixture {
    MacroCardFixture() {
        api_.set_config_files(
            {{"printer.cfg", "[include helix_macros.cfg]\n"}, {"helix_macros.cfg", kMacroPack}});
        helix::ui::timelapse_macro_card().init_subjects();
        // The checkout a local install leaves under HOME.
        repo_ = std::string(std::getenv("HOME")) + "/moonraker-timelapse";
        std::filesystem::create_directories(repo_ + "/klipper_macro");
        std::ofstream(repo_ + "/klipper_macro/timelapse.cfg")
            << "[gcode_macro TIMELAPSE_TAKE_FRAME]\n";
        helix::ui::timelapse_macro_card().set_process_runner(git_.runner());
    }
    ~MacroCardFixture() override {
        git_.held.store(false);
        settle_until([] { return !helix::ui::timelapse_macro_card().repair_running(); });
        helix::ui::UpdateQueue::instance().drain();
        helix::ui::timelapse_macro_card().set_process_runner({});
        helix::ui::timelapse_macro_card().clear();
        get_printer_state().set_hardware(helix::PrinterDiscovery{});
        get_printer_state().clear_moonraker_locality();
    }
    std::string repo_;
    RepairRunner git_;
    static MacroCard card() {
        return helix::ui::timelapse_macro_card().card();
    }
    std::string staged_macros() {
        return api_.get_uploaded_config("helix_macros.cfg").value_or("");
    }

    MoonrakerClientMock client_;
    helix::PrinterState state_;
    MoonrakerAPIMock api_{client_, state_};
};
} // namespace

TEST_CASE_METHOD(MacroCardFixture,
                 "the macro card includes the timelapse macros through helix_macros.cfg",
                 "[timelapse][macro_card]") {
    enum class Broken { Nothing, NoCheckoutFile, UnreadableMacros };
    struct Row {
        const char* name;
        bool helpers;
        bool frame;
        bool objects_in; ///< Klipper's object list has arrived
        bool local;      ///< Moonraker is on this host
        Broken broken;
        MacroCard card;
    };
    const Row row = GENERATE(
        Row{"helpers and no frame macro", true, false, true, true, Broken::Nothing,
            MacroCard::RestartKlipper},
        Row{"no helpers", false, false, true, true, Broken::Nothing, MacroCard::IncludeLine},
        Row{"frame macro loaded", true, true, true, true, Broken::Nothing, MacroCard::None},
        Row{"objects not in yet", false, false, false, true, Broken::Nothing, MacroCard::None},
        Row{"remote Moonraker", true, false, true, false, Broken::Nothing, MacroCard::IncludeLine},
        Row{"no macro file in the checkout", true, false, true, true, Broken::NoCheckoutFile,
            MacroCard::IncludeLine},
        Row{"helix_macros.cfg unreadable", true, false, true, true, Broken::UnreadableMacros,
            MacroCard::IncludeLine});
    INFO(row.name);
    if (row.broken == Broken::NoCheckoutFile) {
        std::filesystem::remove_all(repo_);
    } else if (row.broken == Broken::UnreadableMacros) {
        api_.set_config_files({{"printer.cfg", "[include helix_macros.cfg]\n"}});
    }
    auto& card_ui = helix::ui::timelapse_macro_card();
    const auto klipper =
        row.objects_in ? klipper_with(row.helpers, row.frame) : helix::PrinterDiscovery{};
    card_ui.refresh(&api_, klipper, row.local);
    if (row.card != MacroCard::None) {
        REQUIRE(settle_until([] { return card() != MacroCard::None; }));
    }
    helix::ui::UpdateQueue::instance().drain();
    CHECK(card() == row.card);

    if (row.card != MacroCard::RestartKlipper) {
        if (row.broken != Broken::UnreadableMacros) {
            CHECK(staged_macros() == kMacroPack);
        }
        return;
    }
    // The checkout's own file by absolute path, never the config-root symlink.
    CHECK(helix::MacroManager::find_timelapse_include(staged_macros()) ==
          helix::MacroManager::timelapse_include_line(repo_));
    // Never during a job: the tap is refused and the offer stays.
    set_job_holds(true);
    card_ui.restart_klipper();
    CHECK(card() == MacroCard::RestartKlipper);
    card_ui.clear();
}

TEST_CASE_METHOD(MacroCardFixture,
                 "opening timelapse settings on an installed plugin shows the macro card",
                 "[timelapse][macro_card]") {
    get_printer_state().set_timelapse_available(true);
    helix::ui::UpdateQueue::instance().drain();
    get_printer_state().set_hardware(klipper_with(true, false));
    get_printer_state().set_moonraker_is_remote(false);
    TimelapseSettingsOverlay overlay(&api_);
    overlay.init_subjects();
    overlay.on_activate();

    REQUIRE(settle_until([] { return card() != MacroCard::None; }));
    CHECK(card() == MacroCard::RestartKlipper);
    CHECK(helix::MacroManager::has_timelapse_include(staged_macros()));
}

TEST_CASE_METHOD(MacroCardFixture,
                 "the macro check puts a detached timelapse checkout back on main",
                 "[timelapse][macro_card][checkout_repair]") {
    auto& card_ui = helix::ui::timelapse_macro_card();
    const std::string git = "git -C " + repo_ + " ";
    const auto repaired = [this] {
        return !helix::ui::timelapse_macro_card().repair_running() && !git_.recorded().empty();
    };

    SECTION("detached and clean, with the macros already loaded: switched to main") {
        git_.head_exit = 1;
        const auto klipper = klipper_with(true, true);
        card_ui.refresh(&api_, klipper, true);
        REQUIRE(settle_until(repaired));
        CHECK(git_.recorded() == std::vector<std::string>{
                                     git + "symbolic-ref -q HEAD",
                                     git + "status --porcelain",
                                     git + "rev-parse -q --verify refs/heads/main",
                                     git + "merge-base --is-ancestor HEAD refs/heads/main",
                                     git + "checkout -q main",
                                 });
        CHECK(card() == MacroCard::None);
        // Moonraker re-reads the entry, so clients stop reporting it detached.
        helix::ui::UpdateQueue::instance().drain();
        CHECK(client_.impl().last_update_refresh_name() == "timelapse");
    }
    SECTION("already on a branch: one look, nothing changed") {
        git_.head_exit = 0;
        const auto klipper = klipper_with(true, true);
        card_ui.refresh(&api_, klipper, true);
        REQUIRE(settle_until(repaired));
        CHECK(git_.recorded() == std::vector<std::string>{git + "symbolic-ref -q HEAD"});
        helix::ui::UpdateQueue::instance().drain();
        CHECK(client_.impl().last_update_refresh_name().empty());

        card_ui.refresh(&api_, klipper, true);
        REQUIRE(settle_until([this] { return git_.recorded().size() == 2; }));
        CHECK(git_.recorded().back() == git + "symbolic-ref -q HEAD");
    }
    SECTION("a job holds the machine: no git until a later open") {
        git_.head_exit = 1;
        set_job_holds(true);
        const auto klipper = klipper_with(true, true);
        card_ui.refresh(&api_, klipper, true);
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(card_ui.repair_running());
        CHECK(git_.recorded().empty());

        set_job_holds(false);
        card_ui.refresh(&api_, klipper, true);
        REQUIRE(settle_until(repaired));
        CHECK(git_.recorded().back() == git + "checkout -q main");
    }
    SECTION("cancelled during the probes: the checkout never starts") {
        git_.head_exit = 1;
        git_.held.store(true);
        const auto klipper = klipper_with(true, true);
        card_ui.refresh(&api_, klipper, true);
        card_ui.cancel_repair();
        git_.held.store(false);
        REQUIRE(settle_until(repaired));
        helix::ui::UpdateQueue::instance().drain();
        CHECK(git_.recorded().back() == git + "merge-base --is-ancestor HEAD refs/heads/main");
        CHECK(client_.impl().last_update_refresh_name().empty());
    }
    SECTION("Moonraker on another host: no git at all") {
        git_.head_exit = 1;
        const auto klipper = klipper_with(true, true);
        card_ui.refresh(&api_, klipper, false);
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(card_ui.repair_running());
        CHECK(git_.recorded().empty());
    }
}

TEST_CASE_METHOD(MacroCardFixture,
                 "a checkout repair started by timelapse settings finishes after it closes",
                 "[timelapse][macro_card][checkout_repair]") {
    get_printer_state().set_timelapse_available(true);
    helix::ui::UpdateQueue::instance().drain();
    get_printer_state().set_hardware(klipper_with(true, true));
    get_printer_state().set_moonraker_is_remote(false);
    git_.head_exit = 1;
    git_.held.store(true);
    {
        TimelapseSettingsOverlay overlay(&api_);
        overlay.init_subjects();
        overlay.on_activate();
        REQUIRE(helix::ui::timelapse_macro_card().repair_running());
        overlay.on_deactivate(DeactivateReason::NavigateAway);
    }
    git_.held.store(false);
    REQUIRE(settle_until([] { return !helix::ui::timelapse_macro_card().repair_running(); }));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(git_.recorded().back() == "git -C " + repo_ + " checkout -q main");
}

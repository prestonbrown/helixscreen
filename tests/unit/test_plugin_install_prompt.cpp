// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_plugin_install_prompt.cpp
 * @brief The HelixPrint plugin install prompt Print Select shows after discovery
 *
 * The prompt opens when discovery reports the plugin absent (0), and only then:
 * never on -1 (not probed yet) or 1 (installed). An install from it must leave
 * Moonraker able to load the plugin, which takes a Moonraker restart, because
 * install.sh always runs with --no-restart. It never opens while a job holds the
 * machine, and at most once a session: not again after it was answered, and not
 * after the user uninstalled the plugin from Advanced. Closing it snoozes it for
 * seven days; Don't ask again and an uninstall stop it for good. These cases drive the
 * real panels' observers over a mock Moonraker client, with install.sh replaced
 * by a stub.
 */

#include "ui_modal.h"
#include "ui_panel_advanced.h"
#include "ui_panel_print_select.h"

#include "../test_helpers/advanced_panel_test_access.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/display_manager_test_access.h"
#include "../test_helpers/helix_plugin_installer_test_access.h"
#include "../test_helpers/plugin_script_sandbox.h"
#include "../test_helpers/plugin_self_heal_test_access.h"
#include "../test_helpers/print_select_detail_view_test_access.h"
#include "../test_helpers/print_select_panel_fixture.h"
#include "../test_helpers/print_select_panel_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/slow_lane_settle.h"
#include "../ui_test_utils.h"
#include "config.h"
#include "core/http_executor.h"
#include "core/observer_factory.h"
#include "discovery_steps.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "printer_discovery.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// The prompt's preferences open: the wizard done, never declined. The whole
/// config is put back afterwards.
struct PromptConfigScope {
    PromptConfigScope() : cfg(Config::get_instance()), saved(ConfigTestAccess::data(*cfg)) {
        cfg->set<bool>("/wizard_completed", true);
        cfg->set<bool>(cfg->df() + "wizard_completed", true);
        cfg->set<bool>("/plugin_install_declined", false);
        cfg->set<int64_t>("/plugin_prompt_snoozed_at", 0);
        cfg->set<int>("/plugin_prompt_unmeasured_starts", 0);
    }
    ~PromptConfigScope() {
        ConfigTestAccess::data(*cfg) = saved;
    }
    PromptConfigScope(const PromptConfigScope&) = delete;
    PromptConfigScope& operator=(const PromptConfigScope&) = delete;

    Config* cfg;
    json saved;
};

struct PromptFixture : PrintSelectGlobalStateReset, PrintSelectPanelFixture {
    PromptConfigScope prefs;
    test::PluginScriptSandbox scripts{PrintSelectPanelTestAccess::plugin_installer(*panel_)};

    static constexpr int64_t kDay = 24 * 60 * 60;
    static constexpr int64_t kReal = 1800000000;
    static inline int64_t sim_now = kReal;

    PromptFixture() {
        reset_session();
        sim_now = kReal;
        HelixPluginInstaller::set_prompt_clock([] { return sim_now; });
        // The startup check of the plugin would run install.sh --relink on
        // every report; its own cases below turn it back on.
        PluginSelfHealTestAccess::set_ran_this_start(true);
        REQUIRE(prompt() == nullptr);
    }

    ~PromptFixture() override {
        reset_session();
        HelixPluginInstaller::set_prompt_clock(nullptr);
        HelixPluginInstaller::set_addon_check(nullptr);
        PluginSelfHealTestAccess::set_ran_this_start(true);
    }

    void set_plugin_installed(bool installed) {
        get_printer_state().set_helix_plugin_installed(installed);
        drain();
    }

    static void reset_session() {
        HelixPluginInstallerTestAccess::reset_prompt_session();
    }

    /// The app starting again @p at, and discovery reporting the plugin absent.
    void start_at(int64_t at) {
        reset_session();
        sim_now = at;
        set_plugin_installed(true);
        set_plugin_installed(false);
    }

    /// The open install prompt, or null.
    lv_obj_t* prompt() {
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        if (dialog && lv_obj_find_by_name(dialog, "btn_install")) {
            return dialog;
        }
        return nullptr;
    }

    /// Tap @p name and leave whatever it handed to the slow lane in flight.
    void press(const char* name) {
        lv_obj_t* dialog = prompt();
        REQUIRE(dialog != nullptr);
        lv_obj_t* button = lv_obj_find_by_name(dialog, name);
        REQUIRE(button != nullptr);
        // The modal's handlers run inside send_event; no render pass is needed.
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
    }

    /// Tap @p name; Install hands install.sh to the slow lane, so its outcome is waited for.
    void click(const char* name) {
        press(name);
        test::settle_slow_lane([&] { drain(); });
    }

    std::string result_message() {
        lv_obj_t* dialog = prompt();
        REQUIRE(dialog != nullptr);
        lv_obj_t* label = lv_obj_find_by_name(dialog, "result_message");
        REQUIRE(label != nullptr);
        return lv_label_get_text(label);
    }

    int moonraker_restarts() const {
        return mock_client_.call_count("server.restart");
    }

    /// Discovery's own plugin probe, run against the mock client.
    void run_plugin_probe() {
        PrinterDiscovery snapshot;
        const json status = json::object();
        DiscoveryContext ctx{*api_,   mock_client_, api_->hardware(), snapshot, status,
                             nullptr, nullptr,      nullptr,          1,        false,
                             false};
        bool ran = false;
        for (const DiscoveryStep& step : discovery_core_steps()) {
            if (std::string(step.name) == "helix_plugin_check") {
                step.run(ctx);
                ran = true;
            }
        }
        REQUIRE(ran);
        drain();
    }

    int plugin_state() {
        return get_printer_state().plugin_status_state().helix_plugin_state();
    }
};

} // namespace

TEST_CASE_METHOD(PromptFixture, "the install prompt opens only when the plugin is known absent",
                 "[plugin_installer][print_select]") {
    SECTION("installed: no prompt") {
        set_plugin_installed(true);
        CHECK(prompt() == nullptr);
    }
    SECTION("absent, never answered: the prompt opens") {
        prefs.cfg->get_json("").erase("plugin_install_declined");
        set_plugin_installed(false);
        CHECK(prompt() != nullptr);
    }
}

TEST_CASE_METHOD(PromptFixture, "the install prompt stays closed once declined",
                 "[plugin_installer][print_select]") {
    prefs.cfg->set<bool>("/plugin_install_declined", true);
    set_plugin_installed(false);
    CHECK(prompt() == nullptr);
}

TEST_CASE_METHOD(PromptFixture, "the install prompt opens with beta features off",
                 "[plugin_installer][print_select]") {
    prefs.cfg->set<bool>("/beta_features", false);
    set_plugin_installed(false);
    CHECK(prompt() != nullptr);
}

TEST_CASE_METHOD(PromptFixture, "closing the install prompt snoozes it for seven days",
                 "[plugin_installer][print_select]") {
    set_plugin_installed(false);
    REQUIRE(prompt() != nullptr);

    SECTION("Not Now") {
        click("btn_cancel");
    }
    SECTION("Done") {
        click("btn_done");
    }
    SECTION("a tap on the backdrop") {
        lv_obj_t* backdrop = ModalStack::instance().backdrop_for(prompt());
        REQUIRE(backdrop != nullptr);
        lv_obj_send_event(backdrop, LV_EVENT_CLICKED, nullptr);
        drain();
    }
    SECTION("the result of a failed install") {
        scripts.write_script("exit 1");
        click("btn_install");
        click("btn_ok");
    }
    REQUIRE(prompt() == nullptr);

    start_at(kReal + 7 * kDay - 1);
    CHECK(prompt() == nullptr);
    start_at(kReal + 7 * kDay);
    CHECK(prompt() != nullptr);
}

TEST_CASE_METHOD(PromptFixture, "an install prompt the app closed is not snoozed",
                 "[plugin_installer][print_select]") {
    set_plugin_installed(false);
    REQUIRE(prompt() != nullptr);
    Modal::hide(prompt(), ModalCloseReason::External);
    drain();
    REQUIRE(prompt() == nullptr);

    start_at(kReal + kDay);
    CHECK(prompt() != nullptr);
}

TEST_CASE_METHOD(PromptFixture, "Don't ask again outlasts the snooze",
                 "[plugin_installer][print_select]") {
    set_plugin_installed(false);
    REQUIRE(prompt() != nullptr);
    lv_obj_t* checkbox = lv_obj_find_by_name(prompt(), "dont_ask_checkbox");
    REQUIRE(checkbox != nullptr);
    lv_obj_add_state(checkbox, LV_STATE_CHECKED);

    SECTION("Not Now") {
        click("btn_cancel");
    }
    SECTION("a tap on the backdrop") {
        lv_obj_send_event(ModalStack::instance().backdrop_for(prompt()), LV_EVENT_CLICKED, nullptr);
        drain();
    }
    SECTION("ESC") {
        uint32_t key = LV_KEY_ESC;
        lv_obj_send_event(ModalStack::instance().backdrop_for(prompt()), LV_EVENT_KEY, &key);
        drain();
    }
    REQUIRE(prompt() == nullptr);

    start_at(kReal + 365 * kDay);
    CHECK(prompt() == nullptr);
}

TEST_CASE_METHOD(PromptFixture, "the install prompt is not offered where the plugin cannot load",
                 "[plugin_installer][print_select]") {
    HelixPluginInstaller::set_addon_check([] { return false; });
    HelixPluginInstaller& installer = PrintSelectPanelTestAccess::plugin_installer(*panel_);

    SECTION("on this machine: closed") {
        installer.set_url_source([] { return std::string("ws://127.0.0.1:7125/websocket"); });
        set_plugin_installed(false);
        CHECK(prompt() == nullptr);
    }
    SECTION("a remote Moonraker's processes say nothing: offered") {
        installer.set_url_source([] { return std::string("ws://203.0.113.9:7125/websocket"); });
        set_plugin_installed(false);
        CHECK(prompt() != nullptr);
    }
}

TEST_CASE_METHOD(PromptFixture,
                 "the install prompt reads the live connection, not a URL an observer copied",
                 "[plugin_installer][print_select]") {
    HelixPluginInstaller& installer = PrintSelectPanelTestAccess::plugin_installer(*panel_);
    // The API's own URL is all the installer has: no connection observer hands
    // it one.
    installer.set_url_source([this] { return api_->get_websocket_url(); });

    SECTION("a printer that is this machine gets the local prompt") {
        mock_client_.connect("ws://127.0.0.1:7125/websocket", []() {}, []() {});
        set_plugin_installed(false);
        lv_obj_t* dialog = prompt();
        REQUIRE(dialog != nullptr);
        CHECK(lv_obj_find_by_name(dialog, "btn_install") != nullptr);
        CHECK(installer.is_local_moonraker());
    }
    SECTION("before any URL is known the prompt waits instead of guessing remote") {
        mock_client_.connect("", []() {}, []() {});
        set_plugin_installed(false);
        // No dialog of either mode, not merely no install button.
        CHECK(ModalStack::instance().empty());

        mock_client_.connect("ws://127.0.0.1:7125/websocket", []() {}, []() {});
        PrintSelectPanelTestAccess::recheck_plugin_prompt(*panel_);
        drain();
        CHECK(prompt() != nullptr);
        CHECK(installer.is_local_moonraker());
    }
}

TEST_CASE_METHOD(PromptFixture, "a prompt dismissed with no clock waits seven starts, not forever",
                 "[plugin_installer][print_select]") {
    start_at(30);
    REQUIRE(prompt() != nullptr);
    click("btn_cancel");

    for (int start = 1; start < kPluginPromptMaxUnmeasuredStarts; ++start) {
        start_at(30);
        CHECK(prompt() == nullptr);
    }
    start_at(30);
    CHECK(prompt() != nullptr);
}

TEST_CASE_METHOD(PromptFixture, "an install from the prompt restarts Moonraker to load the plugin",
                 "[plugin_installer][print_select]") {
    scripts.write_script("exit 0");
    set_plugin_installed(false);
    REQUIRE(prompt() != nullptr);
    const int restarts_before = moonraker_restarts();

    click("btn_install");

    CHECK(scripts.script_args() == "--no-restart --auto ");
    CHECK(moonraker_restarts() == restarts_before + 1);
    CHECK(result_message().find("restarting") != std::string::npos);
}

TEST_CASE_METHOD(PromptFixture, "a failed install from the prompt restarts nothing",
                 "[plugin_installer][print_select]") {
    scripts.write_script("exit 1");
    set_plugin_installed(false);
    REQUIRE(prompt() != nullptr);
    const int restarts_before = moonraker_restarts();

    click("btn_install");

    CHECK(moonraker_restarts() == restarts_before);
    CHECK(result_message().find("restarting") == std::string::npos);

    // The failure shows its own icon in place of the success one.
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(prompt(), "result_icon_failed")));
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(prompt(), "result_icon")));
}

TEST_CASE_METHOD(PromptFixture,
                 "an install whose prompt closed while it ran still restarts Moonraker and toasts",
                 "[plugin_installer][print_select]") {
    scripts.write_script("exit 0");
    set_plugin_installed(false);
    REQUIRE(prompt() != nullptr);
    const int restarts_before = moonraker_restarts();
    std::vector<std::pair<ToastSeverity, std::string>> toasts;
    ui::set_test_toast_hook([&](ToastSeverity severity, const std::string& message, uint32_t) {
        toasts.emplace_back(severity, message);
    });

    press("btn_install");
    // The outcome lands on this thread only when the queue drains, so the
    // dialog is closed before it can.
    Modal::hide(prompt(), ModalCloseReason::BackdropTap);
    test::settle_slow_lane([&] { drain(); });

    CHECK(scripts.script_args() == "--no-restart --auto ");
    CHECK(moonraker_restarts() == restarts_before + 1);
    REQUIRE(toasts.size() == 1);
    CHECK(toasts[0].first == ToastSeverity::SUCCESS);
    CHECK(toasts[0].second.find("restarting") != std::string::npos);
    ui::set_test_toast_hook(nullptr);
}

TEST_CASE_METHOD(PromptFixture,
                 "an install that ends while a job holds the machine restarts nothing",
                 "[plugin_installer][print_select]") {
    // install.sh waits for the go file, so it cannot end before the print starts.
    const std::string go = scripts.root + "/go";
    scripts.write_script("while [ ! -f '" + go + "' ]; do sleep 0.01; done\nexit 0");
    set_plugin_installed(false);
    REQUIRE(prompt() != nullptr);
    const int restarts_before = moonraker_restarts();

    press("btn_install");
    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    std::ofstream(go).flush();
    test::settle_slow_lane([&] { drain(); });
    REQUIRE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));

    CHECK(scripts.script_args() == "--no-restart --auto ");
    CHECK(moonraker_restarts() == restarts_before);
    CHECK(result_message().find("Restart Moonraker") != std::string::npos);
}

TEST_CASE_METHOD(PromptFixture,
                 "the detail view's Set up tap opens the prompt wired like the boot-time one",
                 "[plugin_installer][print_select]") {
    PrintSelectPanelTestAccess::build_detail_view(*panel_);
    auto* view = PrintSelectPanelTestAccess::detail_view(*panel_);
    REQUIRE(view != nullptr);
    scripts.write_script("exit 0");

    SECTION("an install restarts Moonraker to load the plugin") {
        PrintSelectDetailViewTestAccess::request_plugin_setup(*view);
        REQUIRE(prompt() != nullptr);
        const int restarts_before = moonraker_restarts();

        click("btn_install");

        CHECK(scripts.script_args() == "--no-restart --auto ");
        CHECK(moonraker_restarts() == restarts_before + 1);
    }

    SECTION("an install is refused while a job holds the machine") {
        PrintSelectDetailViewTestAccess::request_plugin_setup(*view);
        REQUIRE(prompt() != nullptr);
        test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
        drain();
        REQUIRE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));

        click("btn_install");

        CHECK(scripts.script_args().empty());
    }
}

TEST_CASE_METHOD(PromptFixture, "the install prompt stays closed while a job holds the machine",
                 "[plugin_installer][print_select]") {
    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    REQUIRE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));

    set_plugin_installed(false);

    CHECK(prompt() == nullptr);
}

TEST_CASE_METHOD(PromptFixture, "an answered install prompt does not reopen this session",
                 "[plugin_installer][print_select]") {
    set_plugin_installed(false);
    REQUIRE(prompt() != nullptr);
    click("btn_cancel");
    REQUIRE(prompt() == nullptr);

    // A reconnect reports the plugin absent again; a printer switch or a
    // Moonraker restart can pass through installed on the way.
    set_plugin_installed(false);
    CHECK(prompt() == nullptr);
    set_plugin_installed(true);
    set_plugin_installed(false);
    CHECK(prompt() == nullptr);
}

TEST_CASE_METHOD(PromptFixture, "uninstalling from Advanced does not open the install prompt",
                 "[plugin_installer][print_select][advanced]") {
    helix::ui::modal_init_subjects();
    AdvancedPanel advanced{get_printer_state(), nullptr};
    helix::ui::AdvancedPanelTestAccess::set_uninstall_runner(
        advanced, [](HelixPluginInstaller::UninstallCallback done) {
            done(UninstallOutcome::SUCCESS, "removed");
        });
    helix::ui::AdvancedPanelTestAccess::set_moonraker_restarter(advanced, []() {});
    set_plugin_installed(true);

    helix::ui::AdvancedPanelTestAccess::tap_uninstall_row(advanced);
    drain();
    lv_obj_t* confirm = ModalStack::instance().top_dialog();
    REQUIRE(confirm != nullptr);
    lv_obj_t* uninstall = lv_obj_find_by_name(confirm, "btn_primary");
    REQUIRE(uninstall != nullptr);
    lv_obj_send_event(uninstall, LV_EVENT_CLICKED, nullptr);
    drain();

    REQUIRE(get_printer_state().plugin_status_state().helix_plugin_state() == 0);
    CHECK(prompt() == nullptr);

    start_at(kReal + 365 * kDay);
    CHECK(prompt() == nullptr);
}

namespace {

struct NotifyCounter {
    int notifications = 0;
};

} // namespace

TEST_CASE_METHOD(PromptFixture, "a repeated absent report does not notify plugin observers",
                 "[plugin_installer][print_select]") {
    // What a reconnect's discovery does: it reports the same 0 again. The
    // subject notifies only on a change, so observers see one transition.
    NotifyCounter counter;
    auto guard = helix::ui::observe<int>(
        get_printer_state().plugin_status_state().get_helix_plugin_installed_subject(), &counter,
        [](NotifyCounter* c, int) { ++c->notifications; },
        get_printer_state().get_subjects_lifetime());
    drain();
    const int at_attach = counter.notifications;

    set_plugin_installed(false);
    set_plugin_installed(false);
    set_plugin_installed(false);

    CHECK(counter.notifications == at_attach + 1);
}

TEST_CASE_METHOD(PromptFixture, "discovery's probe still reads an absent plugin as absent",
                 "[plugin_installer][print_select]") {
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);

    run_plugin_probe();

    CHECK(plugin_state() == kHelixPluginAbsent);
    CHECK(prompt() != nullptr);
}

TEST_CASE_METHOD(PromptFixture, "an install prompt deferred by a print opens when the print ends",
                 "[plugin_installer][print_select]") {
    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    set_plugin_installed(false);
    REQUIRE(prompt() == nullptr);

    test::set_wire_state(get_printer_state(), PrintJobState::COMPLETE);
    drain();
    REQUIRE_FALSE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));

    // The print's own completion flow gets the screen first.
    CHECK(prompt() == nullptr);
    REQUIRE(PrintSelectPanelTestAccess::plugin_prompt_waiting_for_screen(*panel_));

    PrintSelectPanelTestAccess::recheck_plugin_prompt(*panel_);
    drain();
    CHECK(prompt() != nullptr);
}

TEST_CASE_METHOD(PromptFixture, "a prompt shown after a deferral still opens only once a session",
                 "[plugin_installer][print_select]") {
    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    set_plugin_installed(false);
    test::set_wire_state(get_printer_state(), PrintJobState::COMPLETE);
    drain();
    PrintSelectPanelTestAccess::recheck_plugin_prompt(*panel_);
    drain();
    REQUIRE(prompt() != nullptr);
    click("btn_cancel");
    REQUIRE(prompt() == nullptr);

    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    test::set_wire_state(get_printer_state(), PrintJobState::COMPLETE);
    drain();
    PrintSelectPanelTestAccess::recheck_plugin_prompt(*panel_);
    drain();

    CHECK(prompt() == nullptr);
}

TEST_CASE_METHOD(PromptFixture, "a deferred prompt stays closed when the plugin turns up meanwhile",
                 "[plugin_installer][print_select]") {
    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    set_plugin_installed(false);
    set_plugin_installed(true);

    test::set_wire_state(get_printer_state(), PrintJobState::COMPLETE);
    drain();

    CHECK(prompt() == nullptr);
}

TEST_CASE_METHOD(PromptFixture, "a job that starts while the prompt is open refuses the install",
                 "[plugin_installer][print_select]") {
    std::vector<std::string> warnings;
    helix::ui::set_test_notification_warning_hook(
        [&warnings](const std::string& message) { warnings.push_back(message); });
    scripts.write_script("exit 0");
    set_plugin_installed(false);
    REQUIRE(prompt() != nullptr);
    const int restarts_before = moonraker_restarts();
    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();

    click("btn_install");

    CHECK(scripts.script_args().empty());
    CHECK(moonraker_restarts() == restarts_before);
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find("while printing") != std::string::npos);
}

TEST_CASE_METHOD(PromptFixture, "a deferred prompt waits until the completion modal is closed",
                 "[plugin_installer][print_select]") {
    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    set_plugin_installed(false);
    test::set_wire_state(get_printer_state(), PrintJobState::COMPLETE);
    drain();
    // Stands in for the print-completion modal the lifecycle change puts up.
    lv_obj_t* completion = helix::ui::modal_alert("Print Complete", "benchy.gcode");
    drain();
    REQUIRE(completion != nullptr);

    PrintSelectPanelTestAccess::recheck_plugin_prompt(*panel_);
    drain();
    CHECK(prompt() == nullptr);
    CHECK(ModalStack::instance().top_dialog() == completion);
    CHECK(PrintSelectPanelTestAccess::plugin_prompt_waiting_for_screen(*panel_));

    Modal::hide(completion);
    drain();
    REQUIRE(ModalStack::instance().empty());
    PrintSelectPanelTestAccess::recheck_plugin_prompt(*panel_);
    drain();
    CHECK(prompt() != nullptr);
    CHECK_FALSE(PrintSelectPanelTestAccess::plugin_prompt_waiting_for_screen(*panel_));
}

// ============================================================================
// The startup check of an installed plugin (PluginSelfHeal), as the panel runs it
// ============================================================================

namespace {

/// install.sh stands in for --relink and --relink-owner with @p relink_exit (0 current,
/// 3 re-pointed, 4 nothing of ours, other failed) and for --restart-moonraker with the exit
/// set_restart_exit() gives (0 restarted); the bundled helix_print.py says @p bundled.
struct SelfHealFixture : PromptFixture {
    SelfHealFixture() {
        PluginSelfHealTestAccess::set_ran_this_start(false);
        // No Moonraker process the check can see, until run_moonraker() starts one.
        PluginSelfHealTestAccess::set_proc_root(proc_root());
        set_restart_exit(0);
    }

    ~SelfHealFixture() {
        PluginSelfHealTestAccess::set_proc_root("/proc");
    }

    std::string proc_root() const {
        return scripts.root + "/proc";
    }

    /// A Moonraker process, pid 273, that started @p start_ticks after boot.
    void run_moonraker(const char* start_ticks) {
        using namespace std::string_literals;
        std::filesystem::create_directories(proc_root() + "/273");
        std::ofstream(proc_root() + "/273/cmdline", std::ios::binary)
            << "python\0/home/pi/moonraker/moonraker/moonraker.py\0"s;
        std::ofstream(proc_root() + "/273/stat") << moonraker_stat(start_ticks);
    }

    static std::string moonraker_stat(const char* start_ticks) {
        return std::string("273 (python) S 1 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 ") + start_ticks +
               " 1000 500";
    }

    /// The next --restart-moonraker starts a new Moonraker process at @p start_ticks.
    void restart_starts_moonraker(const char* start_ticks) {
        std::ofstream(scripts.root + "/next_stat") << moonraker_stat(start_ticks);
    }

    void ship(const char* bundled, int relink_exit) {
        std::ofstream(scripts.root + "/moonraker-plugin/helix_print.py")
            << "import os\n\nPLUGIN_VERSION = \"" << bundled << "\"\n";
        scripts.write_script("printf '%s\\n' \"$*\" >> '" + calls_path() + "'\n" +
                             "case \"$2\" in --relink*) exit " + std::to_string(relink_exit) +
                             ";; esac\nif [ \"$1\" = --restart-moonraker ]; then\n" + "  [ ! -e '" +
                             scripts.root + "/next_stat' ] || mv '" + scripts.root +
                             "/next_stat' '" + proc_root() + "/273/stat'\n" + "  exit $(cat '" +
                             scripts.root + "/restart_exit')\nfi\nexit 0");
    }

    void set_restart_exit(int code) {
        std::ofstream(scripts.root + "/restart_exit") << code << "\n";
    }

    std::string calls_path() const {
        return scripts.root + "/calls";
    }

    /// Every install.sh run, one per line, as its arguments.
    std::string calls() const {
        std::ifstream in(calls_path());
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    /// Moonraker restarts the check ran install.sh --restart-moonraker for.
    int restarts() const {
        std::ifstream in(calls_path());
        int count = 0;
        for (std::string line; std::getline(in, line);) {
            count += line == "--restart-moonraker" ? 1 : 0;
        }
        return count;
    }

    /// The check's install.sh runs on the slow lane; wait for it, then for its
    /// outcome on this thread.
    void settle() {
        test::settle_slow_lane([&] { drain(); });
    }

    /// The plugin reads as absent at a new app start, and the check runs again.
    void next_start_reports_absent() {
        set_plugin_installed(true);
        PluginSelfHealTestAccess::set_ran_this_start(false);
        set_plugin_installed(false);
        settle();
    }

    void forget_script_run() {
        std::filesystem::remove(scripts.root + "/args");
    }
};

} // namespace

TEST_CASE_METHOD(SelfHealFixture,
                 "a plugin link left naming a moved install is re-pointed and loaded",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.0.1", 3);
    const int api_restarts_before = moonraker_restarts();
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr); // the dangling link loaded nothing

    run_plugin_probe();
    settle();

    // server.restart keeps the module Moonraker imported; only a new process loads the new file.
    CHECK(calls() == "--no-restart --relink-owner\n--restart-moonraker\n");
    CHECK(moonraker_restarts() == api_restarts_before);
    // The user installed it: an install prompt has nothing to offer.
    PrintSelectPanelTestAccess::recheck_plugin_prompt(*panel_);
    CHECK(prompt() == nullptr);
}

TEST_CASE_METHOD(
    SelfHealFixture,
    "a plugin set to enabled: False reads as not installed, and an install turns it on",
    "[plugin_installer][print_select][self_heal]") {
    // It answers, but serves nothing, while its link and section stay: the
    // startup check must not take that link as a reason to hold the prompt.
    ship("1.0.1", 0);
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", "disabled");

    run_plugin_probe();
    settle();

    CHECK(plugin_state() == kHelixPluginAbsent);
    CHECK_FALSE(get_printer_state().plugin_status_state().service_has_helix_plugin());
    CHECK(scripts.script_args().empty());
    PrintSelectPanelTestAccess::recheck_plugin_prompt(*panel_);
    REQUIRE(prompt() != nullptr);

    scripts.write_script("exit 0");
    const int restarts_before = moonraker_restarts();
    click("btn_install");
    CHECK(scripts.script_args() == "--no-restart --auto ");
    CHECK(moonraker_restarts() == restarts_before + 1);
    click("btn_ok");
    REQUIRE(prompt() == nullptr);

    ScopedEnv enabled("HELIX_MOCK_HELIX_PLUGIN", "1");
    run_plugin_probe();

    CHECK(plugin_state() == kHelixPluginInstalled);
    CHECK_FALSE(get_printer_state().plugin_status_state().disabled());
    CHECK(prompt() == nullptr);
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a running plugin of another version than the app ships is reloaded",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.2.0", 0);
    const int api_restarts_before = moonraker_restarts();
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", "1"); // the mock reports 1.0.1

    run_plugin_probe();
    settle();

    CHECK(calls() == "--no-restart --relink-owner\n--restart-moonraker\n");
    CHECK(moonraker_restarts() == api_restarts_before);
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a running plugin newer than the app ships is neither relinked nor restarted",
                 "[plugin_installer][print_select][self_heal]") {
    // The link would be re-pointed at this app's older plugin if the check ran it.
    ship("0.9.0", 3);
    const int api_restarts_before = moonraker_restarts();
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", "1"); // the mock reports 1.0.1

    run_plugin_probe();
    settle();

    CHECK(calls().empty());
    CHECK(moonraker_restarts() == api_restarts_before);
}

TEST_CASE_METHOD(SelfHealFixture, "a current plugin of the version the app ships is left alone",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.0.1", 0);
    const int restarts_before = restarts();
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", "1");

    run_plugin_probe();
    settle();

    CHECK(scripts.script_args() == "--no-restart --relink-owner ");
    CHECK(restarts() == restarts_before);
}

TEST_CASE_METHOD(SelfHealFixture, "a plugin the user never installed is not installed by the check",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.2.0", 4);
    const int restarts_before = restarts();
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);

    run_plugin_probe();
    settle();

    CHECK(scripts.script_args() == "--no-restart --relink-owner ");
    CHECK(restarts() == restarts_before);
    // Absent for real, so the install prompt follows the check.
    PrintSelectPanelTestAccess::recheck_plugin_prompt(*panel_);
    CHECK(prompt() != nullptr);
}

TEST_CASE_METHOD(SelfHealFixture, "a plugin restart waits for the job to let go",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.0.1", 3);
    const int restarts_before = restarts();
    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    REQUIRE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);

    run_plugin_probe();
    settle();
    CHECK(scripts.script_args() == "--no-restart --relink-owner ");
    CHECK(restarts() == restarts_before);

    test::set_wire_state(get_printer_state(), PrintJobState::COMPLETE);
    drain();
    // The print's own completion flow gets the screen first.
    CHECK(restarts() == restarts_before);
    auto& heal = PrintSelectPanelTestAccess::plugin_self_heal(*panel_);
    REQUIRE(PluginSelfHealTestAccess::restart_waiting_for_screen(heal));

    PluginSelfHealTestAccess::recheck_restart(heal);
    settle();
    CHECK(restarts() == restarts_before + 1);

    test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
    drain();
    PluginSelfHealTestAccess::recheck_restart(heal);
    CHECK(restarts() == restarts_before + 1);
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a deferred plugin restart waits until the completion modal is closed",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.0.1", 3);
    const int restarts_before = restarts();
    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);
    run_plugin_probe();
    settle();
    test::set_wire_state(get_printer_state(), PrintJobState::COMPLETE);
    drain();
    // Stands in for the print-completion modal the lifecycle change puts up.
    lv_obj_t* completion = helix::ui::modal_alert("Print Complete", "benchy.gcode");
    drain();
    REQUIRE(completion != nullptr);
    auto& heal = PrintSelectPanelTestAccess::plugin_self_heal(*panel_);

    PluginSelfHealTestAccess::recheck_restart(heal);
    drain();
    CHECK(restarts() == restarts_before);
    CHECK(PluginSelfHealTestAccess::restart_waiting_for_screen(heal));

    Modal::hide(completion);
    drain();
    REQUIRE(ModalStack::instance().empty());
    PluginSelfHealTestAccess::recheck_restart(heal);
    settle();
    CHECK(restarts() == restarts_before + 1);
    CHECK_FALSE(PluginSelfHealTestAccess::restart_waiting_for_screen(heal));
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a restart Moonraker holds off for a print it reports waits for that job to end",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.0.1", 3);
    set_restart_exit(4);
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);
    std::vector<ToastSeverity> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity severity, const std::string&, uint32_t) { toasts.push_back(severity); });

    run_plugin_probe();
    settle();
    REQUIRE(restarts() == 1);
    auto& heal = PrintSelectPanelTestAccess::plugin_self_heal(*panel_);
    CHECK(PluginSelfHealTestAccess::restart_waiting_for_job(heal));
    CHECK(toasts.empty());

    set_restart_exit(0);
    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    CHECK(restarts() == 1);
    test::set_wire_state(get_printer_state(), PrintJobState::COMPLETE);
    drain();
    REQUIRE(PluginSelfHealTestAccess::restart_waiting_for_screen(heal));
    PluginSelfHealTestAccess::recheck_restart(heal);
    settle();
    CHECK(restarts() == 2);
    CHECK(toasts == std::vector<ToastSeverity>{ToastSeverity::INFO});
}

TEST_CASE_METHOD(SelfHealFixture,
                 "each --restart-moonraker outcome but a print gets one warning and no wait",
                 "[plugin_installer][print_select][self_heal]") {
    // 3: refused or old code; 6: print state unknown; 7: Moonraker not answering.
    const int code = GENERATE(3, 6, 7);
    CAPTURE(code);
    ship("1.0.1", 3);
    set_restart_exit(code);
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);
    std::vector<ToastSeverity> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity severity, const std::string&, uint32_t) { toasts.push_back(severity); });

    run_plugin_probe();
    settle();

    CHECK(restarts() == 1);
    CHECK(toasts == std::vector<ToastSeverity>{ToastSeverity::WARNING});
    auto& heal = PrintSelectPanelTestAccess::plugin_self_heal(*panel_);
    CHECK_FALSE(PluginSelfHealTestAccess::restart_waiting_for_job(heal));
    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    test::set_wire_state(get_printer_state(), PrintJobState::COMPLETE);
    drain();
    CHECK(restarts() == 1);
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a finished restart's toast says the plugin was updated and not that Moonraker "
                 "is restarting",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.0.1", 3);
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);
    std::vector<std::string> messages;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& message, uint32_t) { messages.push_back(message); });

    run_plugin_probe();
    settle();

    REQUIRE(restarts() == 1);
    REQUIRE(messages.size() == 1);
    CHECK(messages[0].find("updated") != std::string::npos);
    CHECK(messages[0].find("restarting") == std::string::npos);
}

// Z-Mod's Moonraker names no service of its own, and a Snapmaker U1's accepts
// a service restart it cannot carry out, so install.sh cannot restart it and
// nothing in a web UI can either: only a reboot loads the new plugin
// (prestonbrown/helixscreen#2086, #2090).
TEST_CASE_METHOD(SelfHealFixture,
                 "a Moonraker with no service of its own is advised a reboot, kept in the history",
                 "[plugin_installer][print_select][self_heal][2086][2090]") {
    ship("1.2.0", 0);
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", "1"); // the mock reports 1.0.1
    set_restart_exit(8);
    // A ui_notification_* call is the path that leaves a history row, and the
    // toast it shows carries the same text.
    std::vector<helix::ui::NotificationEvent> events;
    helix::ui::set_test_notification_event_hook(
        [&](const helix::ui::NotificationEvent& event) { events.push_back(event); });

    run_plugin_probe();
    settle();

    REQUIRE(restarts() == 1);
    REQUIRE(events.size() == 1);
    CHECK(events[0].severity == ToastSeverity::WARNING);
    CHECK(events[0].message == "Reboot the printer to finish the plugin update.");

    // Nothing restarted, so the next start tries again and advises again
    // until a reboot loads the plugin.
    PluginSelfHealTestAccess::set_ran_this_start(false);
    set_plugin_installed(false);
    run_plugin_probe();
    settle();
    CHECK(restarts() == 2);
    CHECK(events.size() == 2);
}

TEST_CASE_METHOD(SelfHealFixture, "a restart Moonraker refused is tried again on the next start",
                 "[plugin_installer][print_select][self_heal][2090]") {
    ship("1.2.0", 0);
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", "1"); // the mock reports 1.0.1
    set_restart_exit(9);

    run_plugin_probe();
    settle();
    REQUIRE(restarts() == 1);

    PluginSelfHealTestAccess::set_ran_this_start(false);
    set_plugin_installed(false);
    run_plugin_probe();
    settle();
    CHECK(restarts() == 2);
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a restart that did not load a plugin Moonraker never ran is tried again",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.0.1", 3);
    set_restart_exit(3);
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);

    run_plugin_probe();
    settle();
    REQUIRE(restarts() == 1);

    next_start_reports_absent();
    CHECK(restarts() == 2);
}

TEST_CASE_METHOD(SelfHealFixture,
                 "the restart leaves the print state to install.sh, which asks Moonraker",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.0.1", 3);
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);
    ScopedEnv inherited("HELIX_JOB_STATE", "idle");
    scripts.write_script("printf '%s %s\\n' \"$*\" \"${HELIX_JOB_STATE:-unset}\" >> '" +
                         calls_path() + "'\n[ \"$2\" = --relink-owner ] && exit 3\nexit 0");

    run_plugin_probe();
    settle();

    CHECK(calls() == "--no-restart --relink-owner unset\n--restart-moonraker unset\n");
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a restart that did not finish gets its one attempt at the next start",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.2.0", 0);
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", "1"); // the mock reports 1.0.1
    auto next_start = [this]() {
        PluginSelfHealTestAccess::set_ran_this_start(false);
        set_plugin_installed(false);
        run_plugin_probe();
        settle();
    };

    set_restart_exit(1); // nothing restarted Moonraker
    run_plugin_probe();
    settle();
    REQUIRE(restarts() == 1);

    set_restart_exit(4); // held off for a print
    next_start();
    REQUIRE(restarts() == 2);

    set_restart_exit(0);
    next_start();
    REQUIRE(restarts() == 3);

    // That one finished and the versions still differ: no more attempts.
    next_start();
    CHECK(restarts() == 3);
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a restart that needs a manual one is asked once per version pair",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.2.0", 0);
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", "1"); // the mock reports 1.0.1
    std::vector<ToastSeverity> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity severity, const std::string&, uint32_t) { toasts.push_back(severity); });
    auto next_start = [this]() {
        PluginSelfHealTestAccess::set_ran_this_start(false);
        set_plugin_installed(false);
        run_plugin_probe();
        settle();
    };

    // 6 and 7 can clear by themselves: the next start tries again.
    set_restart_exit(7);
    run_plugin_probe();
    settle();
    REQUIRE(restarts() == 1);
    set_restart_exit(6);
    next_start();
    REQUIRE(restarts() == 2);

    // Moonraker refused, or kept the old plugin: one warning for this pair.
    set_restart_exit(3);
    next_start();
    REQUIRE(restarts() == 3);
    next_start();
    CHECK(restarts() == 3);
    CHECK(toasts.size() == 3);

    // An app update brings a new pair, which gets one fresh attempt.
    ship("1.3.0", 0);
    set_restart_exit(3);
    next_start();
    CHECK(restarts() == 4);
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a restart that kept Moonraker's process is asked again until a new one runs "
                 "the old plugin (#2252)",
                 "[plugin_installer][print_select][self_heal][2252]") {
    ship("1.2.0", 0);
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", "1"); // the mock reports 1.0.1
    auto next_start = [this]() {
        PluginSelfHealTestAccess::set_ran_this_start(false);
        set_plugin_installed(false);
        run_plugin_probe();
        settle();
    };
    run_moonraker("100");

    // The script says Moonraker restarted, but the same process still runs.
    set_restart_exit(3);
    run_plugin_probe();
    settle();
    REQUIRE(restarts() == 1);
    next_start();
    REQUIRE(restarts() == 2);

    // The restart brings up a new process, which still runs the old plugin: final.
    restart_starts_moonraker("900");
    next_start();
    REQUIRE(restarts() == 3);
    next_start();
    CHECK(restarts() == 3);
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a restart still waiting for a job when the app stops is tried at the next start",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.0.1", 3);
    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);

    run_plugin_probe();
    settle();
    REQUIRE(restarts() == 0);

    // The app stops before the job ends; the next start finds no job.
    test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
    drain();
    next_start_reports_absent();
    CHECK(restarts() == 1);
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a version pair a restart did not fix is not restarted for at the next start",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.2.0", 0);
    const int restarts_before = restarts();
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", "1"); // the mock reports 1.0.1

    run_plugin_probe();
    settle();
    REQUIRE(restarts() == restarts_before + 1);

    // The next app start: Moonraker still runs 1.0.1.
    PluginSelfHealTestAccess::set_ran_this_start(false);
    forget_script_run();
    set_plugin_installed(false);
    run_plugin_probe();
    settle();
    REQUIRE(scripts.script_args() == "--no-restart --relink-owner ");
    CHECK(restarts() == restarts_before + 1);

    // An app update brings a new pair, which gets one attempt.
    ship("1.3.0", 0);
    PluginSelfHealTestAccess::set_ran_this_start(false);
    set_plugin_installed(false);
    run_plugin_probe();
    settle();
    CHECK(restarts() == restarts_before + 2);
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a link re-pointed again after its restart is not restarted for at the next start",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.0.1", 3);
    const int restarts_before = restarts();
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);

    run_plugin_probe();
    settle();
    REQUIRE(restarts() == restarts_before + 1);

    // The next app start: install.sh re-points the same link again.
    forget_script_run();
    next_start_reports_absent();
    REQUIRE(scripts.script_args() == "--no-restart --relink-owner ");
    CHECK(restarts() == restarts_before + 1);

    // A start that finds the link current ends the wait; a later relink is new.
    ship("1.0.1", 0);
    next_start_reports_absent();
    ship("1.0.1", 3);
    next_start_reports_absent();
    CHECK(restarts() == restarts_before + 2);
}

TEST_CASE_METHOD(SelfHealFixture,
                 "the check runs once an app start, and a failed relink waits for the next",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.2.0", 1);
    const int restarts_before = restarts();
    {
        ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", "1");
        run_plugin_probe();
        settle();
    }
    REQUIRE(scripts.script_args() == "--no-restart --relink-owner ");
    CHECK(restarts() == restarts_before);

    forget_script_run();
    set_plugin_installed(false);
    set_plugin_installed(true);
    settle();

    CHECK(scripts.script_args().empty());
    CHECK(restarts() == restarts_before);
}

TEST_CASE_METHOD(SelfHealFixture, "the plugin link is not judged before Moonraker's URL is known",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.0.1", 3);
    HelixPluginInstaller& installer = PrintSelectPanelTestAccess::plugin_installer(*panel_);
    std::string url;
    installer.set_url_source([&url] { return url; });
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);

    run_plugin_probe();
    settle();
    // Nothing ran and the start's one check is still to come.
    CHECK(calls().empty());

    url = "ws://127.0.0.1:7125/websocket";
    PrintSelectPanelTestAccess::plugin_self_heal(*panel_).on_plugin_reported();
    settle();
    CHECK(calls() == "--no-restart --relink-owner\n--restart-moonraker\n");
}

TEST_CASE_METHOD(SelfHealFixture, "a remote Moonraker's plugin is only reported, never relinked",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.2.0", 3);
    PrintSelectPanelTestAccess::plugin_installer(*panel_).set_url_source(
        [] { return std::string("ws://203.0.113.5:7125/websocket"); });
    const int restarts_before = restarts();
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", "1");

    run_plugin_probe();
    settle();

    CHECK(scripts.script_args().empty());
    CHECK(restarts() == restarts_before);
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a copy beside the printer's install leaves the plugin link and Moonraker alone",
                 "[plugin_installer][print_select][self_heal][side_install]") {
    // The host's init script starts the install at /home/pi/helixscreen, under
    // its own root; this app's tree is the sandbox.
    const std::string host = scripts.root + "/host";
    std::filesystem::create_directories(host + "/etc/init.d");
    std::ofstream(host + "/etc/init.d/S99helixscreen")
        << "#!/bin/sh\nDAEMON_DIR=\"/home/pi/helixscreen\"\n";
    std::filesystem::create_directories(host + "/home/pi");
    PrintSelectPanelTestAccess::plugin_installer(*panel_).set_service_definition_root(host);
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);

    SECTION("another live install: no relink, no restart") {
        ship("1.2.0", 3);
        std::filesystem::create_directories(host + "/home/pi/helixscreen/bin");
        std::ofstream(host + "/home/pi/helixscreen/bin/helix-screen") << "";

        run_plugin_probe();
        settle();

        CHECK(calls().empty());
    }

    SECTION("the service starts this tree: a broken link is still repaired") {
        ship("1.0.1", 3);
        std::filesystem::create_directory_symlink(scripts.root, host + "/home/pi/helixscreen");

        run_plugin_probe();
        settle();

        CHECK(calls() == "--no-restart --relink-owner\n--restart-moonraker\n");
    }
}

namespace {

/// An active DisplayManager from before the panel's setup, so the panel subscribes to its
/// sleep and wake. No init(): the test display sleeps under the software overlay.
struct ActiveDisplay {
    DisplayManager dm;
    std::optional<ActiveDisplayManagerScope> published;
    ActiveDisplay() {
        published.emplace(&dm);
    }
    ~ActiveDisplay() {
        published.reset(); // the settings reinit below must see no published manager
        DisplaySettingsManager::instance().deinit_subjects();
        DisplaySettingsManager::instance().init_subjects();
    }
    ActiveDisplay(const ActiveDisplay&) = delete;
    ActiveDisplay& operator=(const ActiveDisplay&) = delete;
};

struct AsleepPromptFixture : ActiveDisplay, PromptFixture {
    void sleep_display() {
        Config* config = Config::get_instance();
        config->set<int>("/display/screensaver_type", 0);
        config->set<int>("/display/dim_sec", 600);
        config->set<int>("/display/sleep_sec", 60);
        DisplaySettingsManager::instance().deinit_subjects();
        DisplaySettingsManager::instance().init_subjects();
        dm.set_dim_timeout(600);
        lv_display_trigger_activity(nullptr);
        lv_tick_inc(61000);
        dm.check_display_sleep();
        REQUIRE(dm.is_display_sleeping());
    }
};

} // namespace

TEST_CASE_METHOD(AsleepPromptFixture,
                 "a prompt waiting for the screen stops looking while asleep and looks on wake",
                 "[plugin_installer][print_select][sleep]") {
    lv_obj_t* busy = helix::ui::modal_alert("Busy", "a modal holds the screen");
    drain();
    set_plugin_installed(false);
    REQUIRE(PrintSelectPanelTestAccess::plugin_prompt_waiting_for_screen(*panel_));

    sleep_display();
    CHECK_FALSE(PrintSelectPanelTestAccess::plugin_prompt_waiting_for_screen(*panel_));
    Modal::hide(busy);
    drain();
    CHECK(prompt() == nullptr);

    REQUIRE(dm.note_wake_press(10, 10));
    dm.check_display_sleep();
    drain();
    REQUIRE_FALSE(dm.is_display_sleeping());
    CHECK(prompt() != nullptr);
}

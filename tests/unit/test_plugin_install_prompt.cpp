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

TEST_CASE_METHOD(PromptFixture, "when the install prompt opens",
                 "[plugin_installer][print_select]") {
    constexpr const char* kLocal = "ws://127.0.0.1:7125/websocket";
    constexpr const char* kRemote = "ws://203.0.113.9:7125/websocket";
    struct Row {
        const char* name;
        bool installed;
        std::optional<bool> declined; ///< nullopt: the preference was never written
        bool beta;
        const char* no_addon_url; ///< set: the addon check fails, against this Moonraker
        bool printing;
        bool opens;
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"installed", true, false, true, nullptr, false, false},
        {"absent, never answered", false, std::nullopt, true, nullptr, false, true},
        {"declined", false, true, true, nullptr, false, false},
        {"beta features off", false, false, false, nullptr, false, true},
        {"cannot load on this machine", false, false, true, kLocal, false, false},
        // A remote Moonraker's processes say nothing.
        {"remote, addon check fails here", false, false, true, kRemote, false, true},
        {"a job holds the machine", false, false, true, nullptr, true, false},
    }));
    CAPTURE(row.name);
    if (row.declined) {
        prefs.cfg->set<bool>("/plugin_install_declined", *row.declined);
    } else {
        prefs.cfg->get_json("").erase("plugin_install_declined");
    }
    prefs.cfg->set<bool>("/beta_features", row.beta);
    if (row.no_addon_url) {
        HelixPluginInstaller::set_addon_check([] { return false; });
        PrintSelectPanelTestAccess::plugin_installer(*panel_).set_url_source(
            [url = std::string(row.no_addon_url)] { return url; });
    }
    if (row.printing) {
        test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
        drain();
        REQUIRE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));
    }

    set_plugin_installed(row.installed);

    CHECK((prompt() != nullptr) == row.opens);
}

TEST_CASE_METHOD(PromptFixture, "how the install prompt is closed decides when it comes back",
                 "[plugin_installer][print_select]") {
    enum class Close { NotNow, Done, Backdrop, Escape, FailedInstall, ByApp };
    enum class Back { AfterAWeek, NextStart, Never };
    struct Row {
        const char* name;
        Close close;
        bool dont_ask;
        Back back;
    };
    const Row row = GENERATE(values<Row>({
        {"Not Now", Close::NotNow, false, Back::AfterAWeek},
        {"Done", Close::Done, false, Back::AfterAWeek},
        {"backdrop", Close::Backdrop, false, Back::AfterAWeek},
        {"a failed install's result", Close::FailedInstall, false, Back::AfterAWeek},
        {"closed by the app", Close::ByApp, false, Back::NextStart},
        {"Don't ask again, Not Now", Close::NotNow, true, Back::Never},
        {"Don't ask again, backdrop", Close::Backdrop, true, Back::Never},
        {"Don't ask again, ESC", Close::Escape, true, Back::Never},
    }));
    CAPTURE(row.name);
    set_plugin_installed(false);
    REQUIRE(prompt() != nullptr);
    if (row.dont_ask) {
        lv_obj_t* checkbox = lv_obj_find_by_name(prompt(), "dont_ask_checkbox");
        REQUIRE(checkbox != nullptr);
        lv_obj_add_state(checkbox, LV_STATE_CHECKED);
    }
    lv_obj_t* backdrop = ModalStack::instance().backdrop_for(prompt());
    REQUIRE(backdrop != nullptr);
    switch (row.close) {
    case Close::NotNow:
        click("btn_cancel");
        break;
    case Close::Done:
        click("btn_done");
        break;
    case Close::Backdrop:
        lv_obj_send_event(backdrop, LV_EVENT_CLICKED, nullptr);
        break;
    case Close::Escape: {
        uint32_t key = LV_KEY_ESC;
        lv_obj_send_event(backdrop, LV_EVENT_KEY, &key);
        break;
    }
    case Close::FailedInstall:
        scripts.write_script("exit 1");
        click("btn_install");
        click("btn_ok");
        break;
    case Close::ByApp:
        Modal::hide(prompt(), ModalCloseReason::External);
        break;
    }
    drain();
    REQUIRE(prompt() == nullptr);

    if (row.close == Close::NotNow) {
        // Answered: not again this session. A reconnect reports the plugin absent again,
        // and a printer switch or Moonraker restart can pass through installed.
        set_plugin_installed(false);
        CHECK(prompt() == nullptr);
        set_plugin_installed(true);
        set_plugin_installed(false);
        CHECK(prompt() == nullptr);
    }

    switch (row.back) {
    case Back::AfterAWeek:
        start_at(kReal + 7 * kDay - 1);
        CHECK(prompt() == nullptr);
        start_at(kReal + 7 * kDay);
        CHECK(prompt() != nullptr);
        break;
    case Back::NextStart:
        start_at(kReal + kDay);
        CHECK(prompt() != nullptr);
        break;
    case Back::Never:
        start_at(kReal + 365 * kDay);
        CHECK(prompt() == nullptr);
        break;
    }
}

TEST_CASE_METHOD(PromptFixture,
                 "the install prompt reads the live connection, not a URL an observer copied",
                 "[plugin_installer][print_select]") {
    HelixPluginInstaller& installer = PrintSelectPanelTestAccess::plugin_installer(*panel_);
    // The API's own URL is all the installer has: no connection observer hands
    // it one.
    installer.set_url_source([this] { return api_->get_websocket_url(); });

    mock_client_.connect("", []() {}, []() {});
    set_plugin_installed(false);
    // Before any URL is known the prompt waits: no dialog of either mode.
    CHECK(ModalStack::instance().empty());

    mock_client_.connect("ws://127.0.0.1:7125/websocket", []() {}, []() {});
    PrintSelectPanelTestAccess::recheck_plugin_prompt(*panel_);
    drain();
    CHECK(prompt() != nullptr);
    CHECK(installer.is_local_moonraker());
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

TEST_CASE_METHOD(PromptFixture,
                 "what an install from the prompt does, opened at boot or from Set up",
                 "[plugin_installer][print_select]") {
    enum class Print { None, BeforeTap, DuringInstall };
    struct Row {
        const char* name;
        bool from_setup; ///< the detail view's Set up tap, else the boot-time prompt
        int exit_code;
        Print print;
        bool runs;     ///< install.sh runs
        bool restarts; ///< Moonraker restarts, which is what loads the plugin
    };
    const Row row = GENERATE(values<Row>({
        {"boot", false, 0, Print::None, true, true},
        {"set up", true, 0, Print::None, true, true},
        {"failed", false, 1, Print::None, true, false},
        {"job starts while the prompt is open", false, 0, Print::BeforeTap, false, false},
        {"set up, job holds the machine", true, 0, Print::BeforeTap, false, false},
        {"job starts before install.sh ends", false, 0, Print::DuringInstall, true, false},
    }));
    CAPTURE(row.name);
    std::vector<std::string> warnings;
    helix::ui::set_test_notification_warning_hook(
        [&warnings](const std::string& message) { warnings.push_back(message); });
    // install.sh can be held at the go file, so it cannot end before a print starts.
    const std::string go = scripts.root + "/go";
    if (row.print == Print::DuringInstall) {
        scripts.write_script("while [ ! -f '" + go + "' ]; do sleep 0.01; done\nexit 0");
    } else {
        scripts.write_script("exit " + std::to_string(row.exit_code));
    }
    if (row.from_setup) {
        PrintSelectPanelTestAccess::build_detail_view(*panel_);
        auto* view = PrintSelectPanelTestAccess::detail_view(*panel_);
        REQUIRE(view != nullptr);
        PrintSelectDetailViewTestAccess::request_plugin_setup(*view);
    } else {
        set_plugin_installed(false);
    }
    REQUIRE(prompt() != nullptr);
    const int restarts_before = moonraker_restarts();
    const auto start_print = [this] {
        test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
        drain();
        REQUIRE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));
    };

    if (row.print == Print::BeforeTap) {
        start_print();
        click("btn_install");
    } else if (row.print == Print::DuringInstall) {
        press("btn_install");
        start_print();
        std::ofstream(go).flush();
        test::settle_slow_lane([&] { drain(); });
    } else {
        click("btn_install");
    }

    CHECK(scripts.script_args() == (row.runs ? "--no-restart --auto " : ""));
    CHECK(moonraker_restarts() == restarts_before + (row.restarts ? 1 : 0));
    if (!row.runs) {
        if (!row.from_setup) {
            REQUIRE(warnings.size() == 1);
            CHECK(warnings[0].find("while printing") != std::string::npos);
        }
        return;
    }
    if (row.from_setup) {
        return;
    }
    CHECK((result_message().find("restarting") != std::string::npos) == row.restarts);
    if (row.print == Print::DuringInstall) {
        CHECK(result_message().find("Restart Moonraker") != std::string::npos);
    }
    if (row.exit_code != 0) {
        // The failure shows its own icon in place of the success one.
        CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(prompt(), "result_icon_failed")));
        CHECK(lv_obj_is_hidden(lv_obj_find_by_name(prompt(), "result_icon")));
    }
}

TEST_CASE_METHOD(PromptFixture, "an install whose prompt closed while it ran still restarts",
                 "[plugin_installer][print_select]") {
    scripts.write_script("exit 0");
    set_plugin_installed(false);
    REQUIRE(prompt() != nullptr);
    const int restarts_before = moonraker_restarts();
    std::vector<ToastSeverity> toasts;
    ui::set_test_toast_hook(
        [&](ToastSeverity severity, const std::string&, uint32_t) { toasts.push_back(severity); });

    press("btn_install");
    Modal::hide(prompt(), ModalCloseReason::BackdropTap);
    test::settle_slow_lane([&] { drain(); });

    CHECK(moonraker_restarts() == restarts_before + 1);
    CHECK(toasts == std::vector<ToastSeverity>{ToastSeverity::SUCCESS});
    ui::set_test_toast_hook(nullptr);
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

TEST_CASE_METHOD(PromptFixture,
                 "a prompt deferred by a print opens once, after the print's own screens",
                 "[plugin_installer][print_select]") {
    const auto print_and_finish = [this] {
        test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
        drain();
        set_plugin_installed(false);
        REQUIRE(prompt() == nullptr);
        test::set_wire_state(get_printer_state(), PrintJobState::COMPLETE);
        drain();
        REQUIRE_FALSE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));
    };
    print_and_finish();
    // The print's own completion flow gets the screen first.
    CHECK(prompt() == nullptr);
    REQUIRE(PrintSelectPanelTestAccess::plugin_prompt_waiting_for_screen(*panel_));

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

    click("btn_cancel");
    REQUIRE(prompt() == nullptr);
    print_and_finish();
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

// The startup check of an installed plugin (PluginSelfHeal), as the panel runs it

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
        return runs_of("--restart-moonraker");
    }

    /// Times the check ran install.sh over the plugin link.
    int checks() const {
        return runs_of("--no-restart --relink-owner");
    }

    int runs_of(const std::string& args) const {
        std::ifstream in(calls_path());
        int count = 0;
        for (std::string line; std::getline(in, line);) {
            count += line == args ? 1 : 0;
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
    // install.sh asks Moonraker for the print state itself, so none is handed down.
    ScopedEnv inherited("HELIX_JOB_STATE", "idle");
    scripts.write_script("printf '%s %s\\n' \"$*\" \"${HELIX_JOB_STATE:-unset}\" >> '" +
                         calls_path() + "'\n[ \"$2\" = --relink-owner ] && exit 3\nexit 0");
    const int api_restarts_before = moonraker_restarts();
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr); // the dangling link loaded nothing
    std::vector<std::string> messages;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& message, uint32_t) { messages.push_back(message); });

    run_plugin_probe();
    settle();

    // server.restart keeps the module Moonraker imported; only a new process loads the new file.
    CHECK(calls() == "--no-restart --relink-owner unset\n--restart-moonraker unset\n");
    CHECK(moonraker_restarts() == api_restarts_before);
    // The restart is finished, so the toast reports the update, not a restart under way.
    REQUIRE(messages.size() == 1);
    CHECK(messages[0].find("updated") != std::string::npos);
    CHECK(messages[0].find("restarting") == std::string::npos);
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
                 "what the startup check runs for the plugin that is shipped and running",
                 "[plugin_installer][print_select][self_heal]") {
    constexpr const char* kCheck = "--no-restart --relink-owner\n";
    constexpr const char* kCheckAndRestart = "--no-restart --relink-owner\n--restart-moonraker\n";
    struct Row {
        const char* name;
        const char* bundled;
        const char* running; ///< the mock's plugin, which reports 1.0.1; null: none loaded
        int relink_exit;
        bool remote;
        const char* calls;
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"running differs from shipped", "1.2.0", "1", 0, false, kCheckAndRestart},
        // The link would be re-pointed at this app's older plugin if the check ran it.
        {"running is newer", "0.9.0", "1", 3, false, ""},
        {"current", "1.0.1", "1", 0, false, kCheck},
        {"never installed", "1.2.0", nullptr, 4, false, kCheck},
        {"remote Moonraker is only reported", "1.2.0", "1", 3, true, ""},
    }));
    CAPTURE(row.name);
    ship(row.bundled, row.relink_exit);
    if (row.remote) {
        PrintSelectPanelTestAccess::plugin_installer(*panel_).set_url_source(
            [] { return std::string("ws://203.0.113.5:7125/websocket"); });
    }
    const int api_restarts_before = moonraker_restarts();
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", row.running);

    run_plugin_probe();
    settle();

    CHECK(calls() == row.calls);
    CHECK(moonraker_restarts() == api_restarts_before);
    if (!row.running) {
        // Absent for real, so the install prompt follows the check.
        PrintSelectPanelTestAccess::recheck_plugin_prompt(*panel_);
        CHECK(prompt() != nullptr);
    }
}

TEST_CASE_METHOD(SelfHealFixture,
                 "a plugin restart waits for the job and the completion screen, then runs once",
                 "[plugin_installer][print_select][self_heal]") {
    ship("1.0.1", 3);
    test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    drain();
    REQUIRE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", nullptr);

    run_plugin_probe();
    settle();
    CHECK(scripts.script_args() == "--no-restart --relink-owner ");
    CHECK(restarts() == 0);

    test::set_wire_state(get_printer_state(), PrintJobState::COMPLETE);
    drain();
    // The print's own completion flow gets the screen first.
    CHECK(restarts() == 0);
    auto& heal = PrintSelectPanelTestAccess::plugin_self_heal(*panel_);
    REQUIRE(PluginSelfHealTestAccess::restart_waiting_for_screen(heal));

    // Stands in for the print-completion modal the lifecycle change puts up.
    lv_obj_t* completion = helix::ui::modal_alert("Print Complete", "benchy.gcode");
    drain();
    REQUIRE(completion != nullptr);
    PluginSelfHealTestAccess::recheck_restart(heal);
    drain();
    CHECK(restarts() == 0);
    CHECK(PluginSelfHealTestAccess::restart_waiting_for_screen(heal));

    Modal::hide(completion);
    drain();
    REQUIRE(ModalStack::instance().empty());
    PluginSelfHealTestAccess::recheck_restart(heal);
    settle();
    CHECK(restarts() == 1);
    CHECK_FALSE(PluginSelfHealTestAccess::restart_waiting_for_screen(heal));

    test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
    drain();
    PluginSelfHealTestAccess::recheck_restart(heal);
    CHECK(restarts() == 1);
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
}

TEST_CASE_METHOD(SelfHealFixture, "which app starts restart Moonraker for the plugin",
                 "[plugin_installer][print_select][self_heal][2090]") {
    struct Start {
        const char* bundled;
        int relink_exit;
        int restart_exit;
        int restarts;          ///< restarts asked for, all starts so far
        bool printing = false; ///< a job runs during this start and is gone by the next
        int toasts = -1;       ///< toasts so far, where it matters
    };
    struct Life {
        const char* name;
        bool running; ///< the mock's plugin loads and reports 1.0.1
        std::vector<Start> starts;
    };
    // restart exit: 0 done, 1 did not finish, 3 refused or old code, 4 held off for a
    // print, 6 print state unknown, 7 not answering, 8 needs a reboot, 9 refused.
    const Life life = GENERATE(values<Life>({
        {"refused is tried again", true, {{"1.2.0", 0, 9, 1}, {"1.2.0", 0, 9, 2}}},
        {"needing a reboot is tried again", true, {{"1.2.0", 0, 8, 1}, {"1.2.0", 0, 8, 2}}},
        {"a plugin Moonraker never ran is tried again",
         false,
         {{"1.0.1", 3, 3, 1}, {"1.0.1", 3, 3, 2}}},
        {"unfinished gets one attempt a start until one finishes",
         true,
         {{"1.2.0", 0, 1, 1}, {"1.2.0", 0, 4, 2}, {"1.2.0", 0, 0, 3}, {"1.2.0", 0, 0, 3}}},
        // 6 and 7 can clear by themselves; 3 is one warning for that version pair, and an
        // app update brings a new pair.
        {"a manual restart is asked once per version pair",
         true,
         {{"1.2.0", 0, 7, 1},
          {"1.2.0", 0, 6, 2},
          {"1.2.0", 0, 3, 3},
          {"1.2.0", 0, 3, 3, false, 3},
          {"1.3.0", 0, 3, 4}}},
        {"still waiting for a job when the app stops",
         false,
         {{"1.0.1", 3, 0, 0, true}, {"1.0.1", 3, 0, 1}}},
        {"a version pair a restart did not fix",
         true,
         {{"1.2.0", 0, 0, 1}, {"1.2.0", 0, 0, 1}, {"1.3.0", 0, 0, 2}}},
        // A start that finds the link current ends the wait; a later relink is new.
        {"a link re-pointed again after its restart",
         false,
         {{"1.0.1", 3, 0, 1}, {"1.0.1", 3, 0, 1}, {"1.0.1", 0, 0, 1}, {"1.0.1", 3, 0, 2}}},
    }));
    CAPTURE(life.name);
    ScopedEnv plugin("HELIX_MOCK_HELIX_PLUGIN", life.running ? "1" : nullptr);
    int toasts = 0;
    helix::ui::set_test_toast_hook([&](ToastSeverity, const std::string&, uint32_t) { ++toasts; });

    for (size_t i = 0; i < life.starts.size(); ++i) {
        const Start& start = life.starts[i];
        CAPTURE(i);
        ship(start.bundled, start.relink_exit);
        set_restart_exit(start.restart_exit);
        if (start.printing) {
            test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
            drain();
        }
        if (i == 0) {
            run_plugin_probe();
            settle();
        } else if (life.running) {
            PluginSelfHealTestAccess::set_ran_this_start(false);
            set_plugin_installed(false);
            run_plugin_probe();
            settle();
        } else {
            next_start_reports_absent();
        }
        // Each start ran the check, so an unchanged restart count is a decision.
        CHECK(checks() == static_cast<int>(i) + 1);
        CHECK(restarts() == start.restarts);
        if (start.toasts >= 0) {
            CHECK(toasts == start.toasts);
        }
        if (start.printing) {
            test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
            drain();
        }
    }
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

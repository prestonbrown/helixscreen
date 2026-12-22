// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_advanced_plugin_uninstall.cpp
 * @brief The Advanced panel's Uninstall HelixPrint Plugin row
 *
 * The row asks for confirmation and only then runs the uninstaller, which
 * removes the plugin's Moonraker component (helix_macros.cfg is kept) and
 * strips any old phase-tracking lines from PRINT_START. These cases pin that
 * the uninstaller runs on the confirm button and on nothing else (cancel,
 * backdrop dismissal), and that helix_plugin_installed clears on both
 * SUCCESS and NEEDS_ATTENTION - the plugin is gone either way - and only a
 * FAILED run leaves it alone.
 *
 * Both install and uninstall restart Moonraker over its API once the script
 * succeeds: the script runs under the service's NoNewPrivileges and cannot
 * sudo, so without that restart Moonraker never loads or drops the plugin.
 * That restart is why both rows refuse, with a warning, while a job holds the
 * machine.
 */

#include "ui_modal.h"
#include "ui_panel_advanced.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/advanced_panel_test_access.h"
#include "../test_helpers/plugin_script_sandbox.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/slow_lane_settle.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <fstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::AdvancedPanelTestAccess;
using helix::ui::UpdateQueue;

namespace {

struct PluginUninstallFixture : LVGLUITestFixture {
    using Outcome = helix::UninstallOutcome;

    AdvancedPanel panel{get_printer_state(), nullptr};

    int uninstall_runs = 0;
    int restarts = 0;
    Outcome uninstall_outcome = Outcome::SUCCESS;

    PluginUninstallFixture() {
        helix::ui::modal_init_subjects();

        // The recorder answers synchronously, the way the real installer does
        // once the script has exited.
        AdvancedPanelTestAccess::set_uninstall_runner(
            panel, [this](helix::HelixPluginInstaller::UninstallCallback done) {
                ++uninstall_runs;
                const char* message = uninstall_outcome == Outcome::SUCCESS ? "removed"
                                      : uninstall_outcome == Outcome::NEEDS_ATTENTION
                                          ? "removed, config needs a look"
                                          : "script failed";
                done(uninstall_outcome, message);
            });

        AdvancedPanelTestAccess::set_moonraker_restarter(panel, [this]() { ++restarts; });

        // The row is only reachable while the plugin is installed.
        get_printer_state().set_helix_plugin_installed(true);
        UpdateQueue::instance().drain();
        REQUIRE(plugin_installed() == 1);
    }

    ~PluginUninstallFixture() override {
        helix::ui::set_test_notification_warning_hook(nullptr);
        helix::test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
        UpdateQueue::instance().drain();
    }

    std::vector<std::string> warnings;

    void start_print() {
        helix::ui::set_test_notification_warning_hook(
            [this](const std::string& message) { warnings.push_back(message); });
        helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
        UpdateQueue::instance().drain();
        REQUIRE(job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));
    }

    bool warned_about_printing() const {
        for (const auto& w : warnings) {
            if (w.find("while printing") != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    int plugin_installed() {
        return lv_subject_get_int(
            get_printer_state().plugin_status_state().get_helix_plugin_installed_subject());
    }

    void tap_row() {
        AdvancedPanelTestAccess::tap_uninstall_row(panel);
        process_lvgl(50);
    }

    /// Answer the confirmation by clicking one of its buttons; the modal
    /// closes itself and the queued follow-ups need the drain.
    void answer_modal(const char* button_name) {
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        lv_obj_t* button = lv_obj_find_by_name(dialog, button_name);
        REQUIRE(button != nullptr);
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
        process_lvgl(50);
        // Install hands install.sh to the slow lane, so its outcome is waited for.
        helix::test::settle_slow_lane();
    }

    /// The install row, then the modal's Install button, with a stub install.sh
    /// running @p script_body. Returns the result text the modal shows.
    std::string install_with_script(const std::string& script_body) {
        helix::test::PluginScriptSandbox scripts(AdvancedPanelTestAccess::plugin_installer(panel));
        scripts.write_script(script_body);
        AdvancedPanelTestAccess::tap_install_row(panel);
        process_lvgl(50);
        answer_modal("btn_install");
        REQUIRE(scripts.script_args() == "--no-restart --auto ");
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        lv_obj_t* message = lv_obj_find_by_name(dialog, "result_message");
        REQUIRE(message != nullptr);
        return lv_label_get_text(message);
    }

    /// Whether the open dialog shows its part named @p name.
    bool shown(const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(ModalStack::instance().top_dialog(), name);
        return obj && !lv_obj_is_hidden(obj) && !lv_obj_is_hidden(lv_obj_get_parent(obj));
    }

    /// A backdrop tap: the dismissal path no button answers.
    void dismiss_modal() {
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
        REQUIRE(backdrop != nullptr);
        lv_obj_send_event(backdrop, LV_EVENT_CLICKED, nullptr);
        process_lvgl(50);
        UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE("the uninstall row asks first, and only a confirmed run uninstalls",
          "[advanced][plugin_installer][1232]") {
    using Outcome = helix::UninstallOutcome;
    enum class Answer { CONFIRM, CANCEL, BACKDROP };
    struct Row {
        const char* name;
        Answer answer;
        Outcome outcome;
        int runs, restarts, installed;
        bool closes; ///< whether the case expects no dialog left up
    };
    // NEEDS_ATTENTION: the plugin's Moonraker component is gone, a config file needs a look.
    const Row rows[] = {
        {"confirmed", Answer::CONFIRM, Outcome::SUCCESS, 1, 1, 0, true},
        {"canceled", Answer::CANCEL, Outcome::SUCCESS, 0, 0, 1, true},
        {"backdrop tap", Answer::BACKDROP, Outcome::SUCCESS, 0, 0, 1, true},
        {"failed", Answer::CONFIRM, Outcome::FAILED, 1, 0, 1, false},
        {"needs attention", Answer::CONFIRM, Outcome::NEEDS_ATTENTION, 1, 1, 0, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PluginUninstallFixture f;
        f.uninstall_outcome = row.outcome;

        f.tap_row();
        CHECK(f.uninstall_runs == 0);
        REQUIRE(ModalStack::instance().top_dialog() != nullptr);
        if (row.answer == Answer::BACKDROP) {
            f.dismiss_modal();
        } else {
            f.answer_modal(row.answer == Answer::CONFIRM ? "btn_primary" : "btn_secondary");
        }

        CHECK(f.uninstall_runs == row.runs);
        CHECK(f.restarts == row.restarts);
        CHECK(f.plugin_installed() == row.installed);
        if (row.closes) {
            CHECK(ModalStack::instance().stack_empty());
        }
    }
}

TEST_CASE_METHOD(PluginUninstallFixture,
                 "a successful install restarts Moonraker and leaves installed to discovery",
                 "[advanced][plugin_installer]") {
    get_printer_state().set_helix_plugin_installed(false);
    UpdateQueue::instance().drain();
    REQUIRE(plugin_installed() == 0);

    const std::string message = install_with_script("exit 0");

    CHECK(restarts == 1);
    CHECK(message.find("restarting") != std::string::npos);
    CHECK((shown("result_title") && !shown("result_title_failed") && !shown("local_button_row")));
    // Files on disk are not a loaded plugin: the reconnect's check decides.
    CHECK(plugin_installed() == 0);
}

TEST_CASE_METHOD(
    PluginUninstallFixture,
    "the Advanced panel's install that ends while a job holds the machine restarts nothing",
    "[advanced][plugin_installer]") {
    get_printer_state().set_helix_plugin_installed(false);
    UpdateQueue::instance().drain();
    helix::test::PluginScriptSandbox scripts(AdvancedPanelTestAccess::plugin_installer(panel));
    // install.sh waits for the go file, so it cannot end before the print starts.
    const std::string go = scripts.root + "/go";
    scripts.write_script("while [ ! -f '" + go + "' ]; do sleep 0.01; done\nexit 0");
    AdvancedPanelTestAccess::tap_install_row(panel);
    process_lvgl(50);
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* install = lv_obj_find_by_name(dialog, "btn_install");
    REQUIRE(install != nullptr);

    lv_obj_send_event(install, LV_EVENT_CLICKED, nullptr);
    start_print();
    std::ofstream(go).flush();
    helix::test::settle_slow_lane();

    CHECK(scripts.script_args() == "--no-restart --auto ");
    CHECK(restarts == 0);
    lv_obj_t* message = lv_obj_find_by_name(dialog, "result_message");
    REQUIRE(message != nullptr);
    CHECK(std::string(lv_label_get_text(message)).find("Restart Moonraker") != std::string::npos);
}

TEST_CASE_METHOD(PluginUninstallFixture, "a failed install restarts nothing",
                 "[advanced][plugin_installer]") {
    get_printer_state().set_helix_plugin_installed(false);
    UpdateQueue::instance().drain();

    const std::string message = install_with_script("exit 1");

    CHECK(restarts == 0);
    CHECK(message.find("restarting") == std::string::npos);
    CHECK((shown("result_title_failed") && !shown("result_title") && shown("btn_ok")));
    CHECK(plugin_installed() == 0);
}

TEST_CASE("a job holding the machine stops install and uninstall", "[advanced][plugin_installer]") {
    struct Row {
        const char* name;
        bool install;
        bool dialog_open; ///< the job starts with the row's dialog already up
    };
    const Row rows[] = {
        {"uninstall row", false, false},
        {"uninstall confirmation open", false, true},
        {"install row", true, false},
        {"install modal open", true, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PluginUninstallFixture f;
        if (row.install) {
            get_printer_state().set_helix_plugin_installed(false);
            UpdateQueue::instance().drain();
        }
        helix::test::PluginScriptSandbox scripts(
            AdvancedPanelTestAccess::plugin_installer(f.panel));
        scripts.write_script("exit 0");
        const auto tap = [&] {
            if (row.install) {
                AdvancedPanelTestAccess::tap_install_row(f.panel);
                f.process_lvgl(50);
            } else {
                f.tap_row();
            }
        };

        if (row.dialog_open) {
            tap();
            REQUIRE(ModalStack::instance().top_dialog() != nullptr);
            f.start_print();
            f.answer_modal(row.install ? "btn_install" : "btn_primary");
        } else {
            f.start_print();
            tap();
            CHECK(ModalStack::instance().stack_empty());
        }

        CHECK(f.uninstall_runs == 0);
        CHECK(scripts.script_args().empty());
        CHECK(f.restarts == 0);
        CHECK(f.plugin_installed() == (row.install ? 0 : 1));
        CHECK(f.warned_about_printing());
    }
}

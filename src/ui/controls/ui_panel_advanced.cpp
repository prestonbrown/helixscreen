// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_advanced.h"

#include "ui_callback_helpers.h"
#include "ui_modal.h"

#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#if !defined(HELIX_PLATFORM_ESP32)
#include "ui_overlay_first_layer_coach.h"
#endif
#include "ui_overlay_timelapse_install.h"
#include "ui_overlay_timelapse_videos.h"
#include "ui_panel_calibration_pid.h"
#if HELIX_HAS_CONSOLE
#include "ui_panel_console.h"
#endif
#if HELIX_HAS_HOST_TERMINAL
#include "ui_panel_host_terminal.h"
#endif
#include "ui_panel_macros.h"
#include "ui_panel_spoolman.h"
#include "ui_plugin_overview_overlay.h"
#include "ui_spoolman_overlay.h"
#include "ui_toast_manager.h"

#include "app_globals.h"
#include "cold_pull_runner.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "exception_policy.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "lvgl.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "src/ui/panel_widgets/shutdown_widget.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

using namespace helix;

// Global instance (singleton pattern matching SettingsPanel)
static std::unique_ptr<AdvancedPanel> g_advanced_panel;

AdvancedPanel& get_global_advanced_panel() {
    // Should be initialized by main.cpp before use
    if (!g_advanced_panel) {
        spdlog::error("[Advanced Panel] get_global_advanced_panel() called before initialization!");
        helix::throw_or_abort(std::runtime_error("AdvancedPanel not initialized"));
    }
    return *g_advanced_panel;
}

// Called by main.cpp to initialize the global instance
void init_global_advanced_panel(PrinterState& printer_state, IMoonrakerAPI* api) {
    g_advanced_panel = std::make_unique<AdvancedPanel>(printer_state, api);
    StaticPanelRegistry::instance().register_destroy("AdvancedPanel",
                                                     []() { g_advanced_panel.reset(); });
}

// CONSTRUCTOR

AdvancedPanel::AdvancedPanel(PrinterState& printer_state, IMoonrakerAPI* api)
    : PanelBase(printer_state, api) {
    plugin_installer_.set_url_source(
        [this]() { return api_ ? api_->get_websocket_url() : std::string(); });
    spdlog::trace("[{}] Constructor", get_name());
}

AdvancedPanel::~AdvancedPanel() {
    deinit_subjects();
}

// PANELBASE IMPLEMENTATION

void AdvancedPanel::init_subjects() {
    // Register XML event callbacks (must be done BEFORE XML is created)
    register_xml_callbacks({
        {"on_advanced_spoolman", on_spoolman_clicked},
        {"on_advanced_spoolman_setup",
         [](lv_event_t*) {
             helix::ui::open_spoolman_settings(get_global_advanced_panel().parent_screen_);
         }},
        {"on_advanced_macros", on_macros_clicked},
        {"on_console_row_clicked", on_console_clicked},
        {"on_host_terminal_row_clicked", on_host_terminal_clicked},
        {"on_host_terminal_enabled_changed",
         [](lv_event_t* e) {
             helix::SettingsManager::instance().set_host_terminal_enabled(
                 helix::ui::event_checked(e));
         }},
        {"on_history_row_clicked", on_history_clicked},
        {"on_helix_plugin_install_clicked", on_helix_plugin_install_clicked},
        {"on_helix_plugin_uninstall_clicked", on_helix_plugin_uninstall_clicked},
        {"on_helix_plugin_overview_clicked",
         [](lv_event_t*) {
             helix::ui::get_plugin_overview_overlay().show(
                 get_global_advanced_panel().parent_screen_);
         }},
        {"on_helix_macros_install_clicked", on_helix_macros_install_clicked},
        {"on_helix_macros_update_clicked", on_helix_macros_update_clicked},
        {"on_helix_macros_uninstall_clicked", on_helix_macros_uninstall_clicked},
        {"on_pid_tuning_clicked", on_pid_tuning_clicked},
        {"on_first_layer_coach_clicked",
         [](lv_event_t*) { get_global_advanced_panel().handle_first_layer_coach_clicked(); }},
        {"on_timelapse_videos_clicked", on_timelapse_videos_clicked},
        {"on_timelapse_setup_clicked", on_timelapse_setup_clicked},
        {"on_advanced_shutdown_clicked", on_advanced_shutdown_clicked},
        {"on_advanced_reboot_clicked", on_advanced_reboot_clicked},
        {"on_cold_pull_row_clicked", [](lv_event_t*) { helix::ui::open_cold_pull_overlay(); }},
    });

    // Note: Input shaping uses on_input_shaper_row_clicked registered by InputShaperPanel
    // Note: Restart row doesn't exist - restart buttons have their own callbacks in
    // ui_emergency_stop.cpp

    UI_MANAGED_SUBJECT_INT(show_notification_history_subject_, 0,
                           "advanced_show_notification_history", subjects_);
    // Runs from StaticSubjectRegistry::deinit_all(), after StaticPanelRegistry
    // may already have destroyed the panel.
    StaticSubjectRegistry::instance().register_deinit("AdvancedPanel", []() {
        if (g_advanced_panel) {
            g_advanced_panel->deinit_subjects();
        }
    });

    subjects_initialized_ = true;
    spdlog::trace("[{}] Event callbacks registered", get_name());
}

void AdvancedPanel::setup(lv_obj_t* panel, lv_obj_t* parent_screen) {
    PanelBase::setup(panel, parent_screen);

    if (!panel_) {
        spdlog::error("[{}] NULL panel", get_name());
        return;
    }

    // Event handlers are bound declaratively via XML event_cb elements
    // No imperative lv_obj_add_event_cb() calls needed

    // The print-active watcher outlives panel navigation (this C++ object is
    // app-lifetime), so a restart queued mid-print still finds its moment
    // after the user has left the panel.
    wire_macro_restart_observer();

    spdlog::debug("[{}] Setup complete", get_name());
}

void AdvancedPanel::deinit_subjects() {
    deinit_subjects_base(subjects_);
}

void AdvancedPanel::on_activate() {
    spdlog::debug("[{}] Activated", get_name());
    // Note: Plugin detection happens automatically in the discovery flow (application.cpp)
    refresh_notification_history_row();
}

void AdvancedPanel::refresh_notification_history_row() {
    // The home layout is only edited on the home screen, so reading it on
    // activation is always current while this panel is up.
    const bool bell_on_home =
        PanelWidgetManager::instance().get_widget_config("home").is_any_copy_placed(
            "notifications");
    lv_subject_set_int(&show_notification_history_subject_, bell_on_home ? 0 : 1);
}

// NAVIGATION HANDLERS

void AdvancedPanel::handle_spoolman_clicked() {
    get_global_spoolman_panel().show(parent_screen_);
}

void AdvancedPanel::handle_macros_clicked() {
    get_global_macros_panel().show(parent_screen_);
}

void AdvancedPanel::handle_console_clicked() {
#if HELIX_HAS_CONSOLE
    get_global_console_panel().show(parent_screen_);
#endif
}

void AdvancedPanel::handle_host_terminal_clicked() {
#if HELIX_HAS_HOST_TERMINAL
    helix::ui::open_host_terminal(parent_screen_);
#endif
}

void AdvancedPanel::handle_history_clicked() {
    get_global_history_dashboard_panel().show(parent_screen_);
}

void AdvancedPanel::handle_pid_tuning_clicked() {
    spdlog::debug("[{}] PID Tuning clicked - opening calibration panel", get_name());

#if defined(HELIX_PLATFORM_ESP32)
    // PID calibration is excluded from the v1 Core+AMS cut; get_global_pid_cal_panel()
    // returns a null-vtable link stub, so init_subjects() below would LoadProhibited.
    helix::ui::show_feature_unavailable_toast();
    return;
#endif

    auto& overlay = get_global_pid_cal_panel();
    overlay.set_api(api_);
    overlay.show(parent_screen_);
}

void AdvancedPanel::handle_first_layer_coach_clicked() {
#if defined(HELIX_PLATFORM_ESP32)
    // The coach is not in the v1 Core+AMS cut, and a reference here would link it.
    helix::ui::show_feature_unavailable_toast();
#else
    auto& overlay = helix::ui::get_global_first_layer_coach_overlay();
    overlay.set_api(api_);
    overlay.show(parent_screen_);
#endif
}

// STATIC EVENT CALLBACKS (registered via lv_xml_register_event_cb)

void AdvancedPanel::on_spoolman_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_spoolman_clicked();
}

void AdvancedPanel::on_macros_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_macros_clicked();
}

void AdvancedPanel::on_console_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_console_clicked();
}

void AdvancedPanel::on_host_terminal_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_host_terminal_clicked();
}

void AdvancedPanel::on_history_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_history_clicked();
}

void AdvancedPanel::on_helix_plugin_install_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_helix_plugin_install_clicked();
}

void AdvancedPanel::on_helix_plugin_uninstall_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_helix_plugin_uninstall_clicked();
}

void AdvancedPanel::on_helix_macros_install_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_helix_macros_install_clicked();
}

void AdvancedPanel::on_helix_macros_update_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_helix_macros_update_clicked();
}

void AdvancedPanel::on_helix_macros_uninstall_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_helix_macros_uninstall_clicked();
}

void AdvancedPanel::on_pid_tuning_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_pid_tuning_clicked();
}

void AdvancedPanel::on_timelapse_videos_clicked(lv_event_t* /*e*/) {
    spdlog::debug("[AdvancedPanel] Timelapse Videos clicked");
    open_timelapse_videos();
}

void AdvancedPanel::on_timelapse_setup_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_timelapse_setup_clicked();
}

void AdvancedPanel::on_advanced_shutdown_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_power_clicked(PowerIntent::Shutdown);
}

void AdvancedPanel::on_advanced_reboot_clicked(lv_event_t* /*e*/) {
    get_global_advanced_panel().handle_power_clicked(PowerIntent::Reboot);
}

// POWER HANDLER — shares the same dialog the home-panel power widget uses

void AdvancedPanel::handle_power_clicked(PowerIntent intent) {
    spdlog::debug("[{}] Power row clicked, opening shutdown dialog", get_name());
    helix::show_shutdown_dialog(api_, shutdown_modal_, object_lifetime_, lv_screen_active(),
                                intent);
}

// TIMELAPSE SETUP HANDLER

void AdvancedPanel::handle_timelapse_setup_clicked() {
    spdlog::info("[{}] Timelapse setup clicked", get_name());
    open_timelapse_install();
}

// HELIX HELPER MACRO HANDLERS (helix_macros.cfg)

bool AdvancedPanel::job_holds_machine_now() const {
    // job_holds_machine, not print_active: a host-side Preparing job has
    // print_active == 0 while the toolhead moves, and restarting Klipper
    // through it kills a job the app has already committed to.
    return lv_subject_get_int(printer_state_.print_state().get_job_holds_machine_subject()) != 0;
}

void AdvancedPanel::handle_helix_macros_install_clicked() {
    spdlog::debug("[{}] Helper macros install clicked", get_name());

#if defined(HELIX_PLATFORM_ESP32)
    // Helper-macro install/update is excluded from the v1 Core+AMS cut;
    // MacroManager is a link stub on this build.
    helix::ui::show_feature_unavailable_toast();
    return;
#endif

    if (!api_) {
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Not connected to printer"),
                                      2000);
        return;
    }

    const int status =
        lv_subject_get_int(printer_state_.plugin_status_state().get_helix_macros_status_subject());
    if (status == static_cast<int>(HelixMacrosStatus::Unknown)) {
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Printer status unknown"), 2000);
        return;
    }
    if (status == static_cast<int>(HelixMacrosStatus::RestartPending)) {
        ToastManager::instance().show(ToastSeverity::INFO,
                                      lv_tr("Macros installed - restart pending"), 3000);
        return;
    }
    if (status != static_cast<int>(HelixMacrosStatus::NotInstalled)) {
        ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Helper macros already installed"),
                                      2000);
        return;
    }

    helix::ui::ConfirmOptions opts;
    opts.owner_token = object_lifetime_.token();
    helix::ui::modal_confirm(
        lv_tr("Install Helper Macros?"),
        job_holds_machine_now()
            ? lv_tr("This installs the HelixScreen helper macros on the printer and adds them "
                    "to printer.cfg. A print is running, so Klipper restarts after it finishes.")
            : lv_tr("This installs the HelixScreen helper macros on the printer, adds them to "
                    "printer.cfg, and restarts Klipper."),
        ModalSeverity::Warning, lv_tr("Install"), [this]() { run_helix_macros_stage(false); },
        opts);
}

void AdvancedPanel::handle_helix_macros_update_clicked() {
    spdlog::debug("[{}] Helper macros update clicked", get_name());

#if defined(HELIX_PLATFORM_ESP32)
    // Helper-macro install/update is excluded from the v1 Core+AMS cut;
    // MacroManager is a link stub on this build.
    helix::ui::show_feature_unavailable_toast();
    return;
#endif

    if (!api_) {
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Not connected to printer"),
                                      2000);
        return;
    }

    const int status =
        lv_subject_get_int(printer_state_.plugin_status_state().get_helix_macros_status_subject());
    if (status != static_cast<int>(HelixMacrosStatus::Outdated)) {
        ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Helper macros are up to date"),
                                      2000);
        return;
    }

    helix::ui::ConfirmOptions opts;
    opts.owner_token = object_lifetime_.token();
    helix::ui::modal_confirm(
        lv_tr("Update Helper Macros?"),
        job_holds_machine_now()
            ? lv_tr("This replaces the printer's helper macros with the current version. A print "
                    "is running, so Klipper restarts after it finishes.")
            : lv_tr("This replaces the printer's helper macros with the current version and "
                    "restarts Klipper."),
        ModalSeverity::Warning, lv_tr("Update"), [this]() { run_helix_macros_stage(true); }, opts);
}

void AdvancedPanel::handle_helix_macros_uninstall_clicked() {
    spdlog::debug("[{}] Helper macros uninstall clicked", get_name());

#if defined(HELIX_PLATFORM_ESP32)
    helix::ui::show_feature_unavailable_toast();
    return;
#endif

    if (!api_) {
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Not connected to printer"),
                                      2000);
        return;
    }

    const int status =
        lv_subject_get_int(printer_state_.plugin_status_state().get_helix_macros_status_subject());
    if (status != static_cast<int>(HelixMacrosStatus::Installed) &&
        status != static_cast<int>(HelixMacrosStatus::Outdated)) {
        ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Helper macros are not installed"),
                                      2000);
        return;
    }
    // The removal ends in a Klipper restart, which a running job cannot survive.
    if (job_holds_machine_now()) {
        ToastManager::instance().show(
            ToastSeverity::INFO, lv_tr("A print is in progress - remove the macros after it ends"),
            3000);
        return;
    }

    helix::ui::ConfirmOptions opts;
    opts.owner_token = object_lifetime_.token();
    helix::ui::modal_confirm(
        lv_tr("Remove Helper Macros?"),
        lv_tr("This deletes the helper macro files and their include lines from printer.cfg, "
              "then restarts Klipper. Print helpers, Layer-mode timelapse and any "
              "[save_variables] HelixScreen added stop working, as do your macros that call "
              "HELIX_ commands."),
        ModalSeverity::Warning, lv_tr("Remove"), [this]() { run_helix_macros_uninstall(); }, opts);
}

void AdvancedPanel::run_helix_macros_uninstall() {
    if (!api_) {
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Not connected to printer"),
                                      2000);
        return;
    }
    // A print may have started while the dialog was open.
    if (job_holds_machine_now()) {
        ToastManager::instance().show(
            ToastSeverity::INFO, lv_tr("A print is in progress - remove the macros after it ends"),
            3000);
        return;
    }

    macro_manager_ = std::make_unique<helix::MacroManager>(*api_, printer_state_.get_discovery());
    macro_manager_->uninstall(
        [this]() {
            spdlog::info("[{}] Helper macros removed", get_name());
            // The same idle re-check install uses: removing takes seconds of HTTP and a
            // print may have started. The files are gone either way; Klipper keeps the
            // macros it loaded until its next restart.
            if (job_holds_machine_now() || !macro_manager_) {
                ToastManager::instance().show(
                    ToastSeverity::SUCCESS,
                    lv_tr("Macros removed. Restart Klipper after the print to finish."), 5000);
                return;
            }
            macro_manager_->request_restart(
                [this]() {
                    ToastManager::instance().show(
                        ToastSeverity::SUCCESS, lv_tr("Helper macros removed - Klipper restarting"),
                        3000);
                },
                [this](const MoonrakerError& err) {
                    spdlog::error("[{}] Klipper restart request failed: {}", get_name(),
                                  err.message);
                    ToastManager::instance().show(
                        ToastSeverity::ERROR,
                        lv_tr("Macros removed, but Klipper did not restart. Restart it to "
                              "finish."),
                        5000);
                });
        },
        [this](const MoonrakerError& err) {
            spdlog::error("[{}] Helper macro removal failed: {}", get_name(), err.message);
            if (err.method == helix::kUninstallBlockedMethod) {
                // Names a line the user has to remove: a toast is too short to read it.
                helix::ui::modal_alert(lv_tr("Helper Macros Not Removed"), err.message.c_str(),
                                       ModalSeverity::Warning);
                return;
            }
            ToastManager::instance().show(ToastSeverity::ERROR,
                                          lv_tr("Failed to remove helper macros"), 4000);
        });
}

void AdvancedPanel::run_helix_macros_stage(bool update) {
    if (!api_) {
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Not connected to printer"),
                                      2000);
        return;
    }

    macro_manager_ = std::make_unique<helix::MacroManager>(*api_, printer_state_.get_discovery());

    auto on_staged = [this, update]() {
        spdlog::info("[{}] Helper macro files staged (update={})", get_name(), update);
        if (restart_helix_macros_when_idle()) {
            return; // restart fired; its callbacks report the outcome
        }
        // A print is active: queue the restart for the print-complete offer.
        // The staged files are safe wherever they sit and activate at
        // whatever Klipper restart happens next, organic or offered.
        printer_state_.plugin_status_state().set_helix_macros_restart_pending(true);
        macro_restart_offer_made_ = false;
        ToastManager::instance().show(
            ToastSeverity::SUCCESS,
            update ? lv_tr("Macros updated. Restart Klipper after the print to activate them.")
                   : lv_tr("Macros installed. Restart Klipper after the print to activate "
                           "them."),
            4000);
    };
    auto on_error = [this](const MoonrakerError& err) {
        spdlog::error("[{}] Helper macro staging failed: {}", get_name(), err.message);
        ToastManager::instance().show(ToastSeverity::ERROR,
                                      lv_tr("Failed to install helper macros"), 4000);
    };

    if (update) {
        macro_manager_->update_files(on_staged, on_error);
    } else {
        macro_manager_->install_files(on_staged, on_error);
    }
}

bool AdvancedPanel::restart_helix_macros_when_idle() {
    // Never restart during an active print; hard-refuse, the caller queues.
    if (job_holds_machine_now() || !macro_manager_) {
        return false;
    }

    // Armed before the request: the restart can leave READY before its
    // acknowledgement arrives, and the watch must see that.
    skips_load_watch_ = helix::skip_wrappers::LoadWatch{};
    skips_load_watching_ = macro_manager_->stages_skips();
    macro_manager_->request_restart(
        [this]() {
            spdlog::info("[{}] Klipper restart accepted; helper macros activating", get_name());
            ToastManager::instance().show(ToastSeverity::SUCCESS,
                                          lv_tr("Klipper restarting - macros activating"), 3000);
        },
        [this](const MoonrakerError& err) {
            spdlog::error("[{}] Klipper restart request failed: {}", get_name(), err.message);
            skips_load_watching_ = false;
            // The files are staged but unactivated: keep offering the restart.
            printer_state_.plugin_status_state().set_helix_macros_restart_pending(true);
            ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Failed to restart Klipper"),
                                          4000);
        });
    return true;
}

void AdvancedPanel::offer_helix_macros_restart() {
    spdlog::info("[{}] Offering the deferred Klipper restart for staged helper macros", get_name());

    helix::ui::ConfirmOptions opts;
    opts.owner_token = object_lifetime_.token();
    helix::ui::modal_confirm(
        lv_tr("Restart Klipper?"),
        lv_tr("The helper macros are installed and activate after Klipper restarts."),
        ModalSeverity::Warning, lv_tr("Restart Now"),
        [this]() {
            if (!restart_helix_macros_when_idle()) {
                // A print started between the offer and this tap. The pending
                // state keeps telling the truth in the row; declining here is
                // a refusal to act, not a loss of the staged files.
                ToastManager::instance().show(ToastSeverity::INFO,
                                              lv_tr("A print is in progress - restart still "
                                                    "pending"),
                                              3000);
            }
        },
        opts);
}

void AdvancedPanel::wire_macro_restart_observer() {
    if (macro_observer_wired_) {
        return;
    }

    macro_job_observer_ = helix::ui::observe<int>(
        printer_state_.print_state().get_job_holds_machine_subject(), this,
        [](AdvancedPanel* self, int holds) {
            // The machine went idle by the same predicate the restart guard
            // uses, so the offer can never pop into a Preparing window.
            if (holds != 0) {
                return;
            }
            const int status = lv_subject_get_int(
                self->printer_state_.plugin_status_state().get_helix_macros_status_subject());
            if (status != static_cast<int>(HelixMacrosStatus::RestartPending)) {
                // A restart landed and activated the macros: re-arm so the
                // next staging gets its own offer.
                self->macro_restart_offer_made_ = false;
                return;
            }
            if (self->macro_restart_offer_made_) {
                return; // one offer per staging
            }
            self->macro_restart_offer_made_ = true;
            self->offer_helix_macros_restart();
        },
        printer_state_.get_subjects_lifetime());
    skips_klippy_observer_ = helix::ui::observe<int>(
        printer_state_.network_state().get_klippy_state_subject(), this,
        [](AdvancedPanel* self, int state) { self->on_klippy_state_for_skips(state); },
        printer_state_.get_subjects_lifetime());
    macro_observer_wired_ = true;
    spdlog::debug("[{}] Macro restart observer wired", get_name());
}

void AdvancedPanel::on_klippy_state_for_skips(int state) {
    if (!skips_load_watching_ || !macro_manager_) {
        return;
    }
    using Verdict = helix::skip_wrappers::LoadWatch::Verdict;
    const Verdict verdict = skips_load_watch_.feed(state == static_cast<int>(KlippyState::READY),
                                                   state == static_cast<int>(KlippyState::ERROR));
    if (verdict == Verdict::Waiting) {
        return;
    }
    skips_load_watching_ = false;
    if (verdict == Verdict::Loaded) {
        spdlog::info("[{}] Klipper is ready with the skip wrappers loaded", get_name());
        return;
    }

    spdlog::error("[{}] Klipper reported an error after loading the skip wrappers; removing them",
                  get_name());
    auto on_error = [this](const MoonrakerError& err) {
        spdlog::error("[{}] Removing the skip wrappers failed: {}", get_name(), err.message);
        ToastManager::instance().show(
            ToastSeverity::ERROR,
            lv_tr("Klipper failed to start. Remove the helix_skips.cfg include from printer.cfg."),
            6000);
    };
    macro_manager_->remove_skips(
        [this, on_error]() {
            macro_manager_->request_restart(
                []() {
                    ToastManager::instance().show(
                        ToastSeverity::WARNING,
                        lv_tr("Klipper failed to start with the skip macros, so they were removed"),
                        6000);
                },
                on_error);
        },
        on_error);
}

// HELIXPRINT PLUGIN HANDLERS

void AdvancedPanel::handle_helix_plugin_install_clicked() {
    spdlog::debug("[{}] HelixPrint Plugin Install clicked", get_name());

    if (helix::ui::refuse_plugin_change_during_job(printer_state_)) {
        return;
    }

    // Double-check plugin isn't already installed (defensive)
    if (printer_state_.plugin_status_state().service_has_helix_plugin()) {
        spdlog::info("[{}] Plugin already installed", get_name());
        ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Plugin already installed"), 2000);
        return;
    }

    plugin_install_modal_.set_installer(&plugin_installer_);
    plugin_install_modal_.set_moonraker_restarter(
        [this]() { return restart_moonraker_for_plugin(); });
    plugin_install_modal_.set_job_gate(
        [this]() { return helix::ui::refuse_plugin_change_during_job(printer_state_); });
    plugin_install_modal_.set_job_check(
        [this]() { return helix::ui::job_blocks_plugin_change(printer_state_); });
    plugin_install_modal_.show(lv_screen_active());
}

bool AdvancedPanel::restart_moonraker_for_plugin() {
    if (moonraker_restarter_) {
        moonraker_restarter_();
        return true;
    }
    return helix::ui::request_moonraker_restart_for_plugin(api_);
}

void AdvancedPanel::handle_helix_plugin_uninstall_clicked() {
    spdlog::debug("[{}] HelixPrint Plugin Uninstall clicked", get_name());

    if (helix::ui::refuse_plugin_change_during_job(printer_state_)) {
        return;
    }

    helix::ui::ConfirmOptions opts;
    opts.owner_token = object_lifetime_.token();
    helix::ui::modal_confirm(
        lv_tr("Uninstall HelixPrint Plugin?"),
        lv_tr("This removes the plugin's Moonraker component and restarts Moonraker. The printer "
              "will briefly disconnect. If old phase-tracking lines are still in PRINT_START, "
              "they are removed too, with backups kept. A Klipper restart applies that."),
        ModalSeverity::Error, lv_tr("Uninstall"), [this]() { run_helix_plugin_uninstall(); }, opts);
}

void AdvancedPanel::run_helix_plugin_uninstall() {
    using UninstallOutcome = helix::UninstallOutcome;

    // A job can start while the confirmation is open.
    if (helix::ui::refuse_plugin_change_during_job(printer_state_)) {
        return;
    }

    auto on_done = [this](UninstallOutcome outcome, const std::string& message) {
        const char* outcome_name = outcome == UninstallOutcome::SUCCESS ? "succeeded"
                                   : outcome == UninstallOutcome::NEEDS_ATTENTION
                                       ? "needs attention"
                                       : "failed";
        spdlog::info("[{}] Plugin uninstall {}: {}", get_name(), outcome_name, message);

        // The plugin itself is gone in both SUCCESS and NEEDS_ATTENTION - only
        // a FAILED uninstall leaves it installed.
        if (outcome != UninstallOutcome::FAILED) {
            helix::HelixPluginInstaller::settle_prompt_for_session();
            plugin_installer_.set_install_declined();
            printer_state_.set_helix_plugin_installed(false);
            restart_moonraker_for_plugin();
        }

        switch (outcome) {
        case UninstallOutcome::SUCCESS:
            ToastManager::instance().show(ToastSeverity::SUCCESS, message.c_str(), 2000);
            break;
        case UninstallOutcome::NEEDS_ATTENTION:
            ToastManager::instance().show(ToastSeverity::WARNING, message.c_str(), 5000);
            break;
        case UninstallOutcome::FAILED:
            ToastManager::instance().show(ToastSeverity::ERROR, message.c_str(), 4000);
            break;
        }
    };

    // The installer forks the bundled script and waits for it right here, on the
    // LVGL thread.
    if (uninstall_runner_) {
        uninstall_runner_(on_done);
    } else {
        plugin_installer_.uninstall_local(on_done);
    }
}

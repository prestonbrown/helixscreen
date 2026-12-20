// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_plugin_install_modal.h"

#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_icon.h"
#include "ui_toast_manager.h"
#include "ui_update_queue.h"

#include "http_executor.h"
#include "i_moonraker_api.h"
#include "print_lifecycle_state.h"
#include "printer_state.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#ifdef HELIX_DISPLAY_SDL
#include <SDL.h>
#endif

namespace {
/// Whether copied text reaches a system clipboard another app pastes from: an SDL window
/// with its video running. False on a framebuffer display.
bool os_clipboard_available() {
#ifdef HELIX_DISPLAY_SDL
    return SDL_WasInit(SDL_INIT_VIDEO) != 0;
#else
    return false;
#endif
}
} // namespace

// ============================================================================
// Configuration
// ============================================================================

void PluginInstallModal::set_installer(helix::HelixPluginInstaller* installer) {
    installer_ = installer;
}

void PluginInstallModal::set_moonraker_restarter(MoonrakerRestarter restarter) {
    moonraker_restarter_ = std::move(restarter);
}

void PluginInstallModal::set_job_gate(JobGate gate) {
    job_gate_ = std::move(gate);
}

void PluginInstallModal::set_job_check(JobCheck check) {
    job_check_ = std::move(check);
}

bool helix::ui::job_blocks_plugin_change(helix::PrinterState& printer_state) {
    return job_holds_machine(printer_state.print_state().get_print_lifecycle());
}

bool helix::ui::refuse_plugin_change_during_job(helix::PrinterState& printer_state) {
    if (!job_blocks_plugin_change(printer_state)) {
        return false;
    }
    NOTIFY_WARNING(lv_tr("Cannot change the HelixPrint plugin while printing"));
    return true;
}

bool helix::ui::request_moonraker_restart_for_plugin(helix::IMoonrakerAPI* api) {
    if (!api) {
        spdlog::warn("[Plugin Install] No Moonraker API - cannot restart Moonraker for the plugin");
        return false;
    }
    api->restart_moonraker(
        []() { spdlog::info("[Plugin Install] Moonraker restart requested for the plugin"); },
        [](const MoonrakerError& error) {
            spdlog::warn("[Plugin Install] Moonraker restart for the plugin failed: {}",
                         error.message);
            helix::ui::queue_update("PluginInstall::restart_failed", []() {
                ToastManager::instance().show(
                    ToastSeverity::WARNING, lv_tr("Restart Moonraker to finish the plugin change"),
                    5000);
            });
        });
    return true;
}

// Static member initialization
bool PluginInstallModal::callbacks_registered_ = false;
PluginInstallModal* PluginInstallModal::s_active_instance_ = nullptr;

// ============================================================================
// Constructor
// ============================================================================

PluginInstallModal::PluginInstallModal() {
    // Register callbacks once before any modal is shown
    register_callbacks();
}

// ============================================================================
// Static Callback Registration
// ============================================================================

void PluginInstallModal::register_callbacks() {
    if (callbacks_registered_) {
        return;
    }
    lv_xml_register_event_cb(nullptr, "on_plugin_install_clicked", install_clicked_cb);
    lv_xml_register_event_cb(nullptr, "on_plugin_copy_clicked", copy_clicked_cb);
    lv_xml_register_event_cb(nullptr, "on_plugin_install_cancel", cancel_clicked_cb);
    lv_xml_register_event_cb(nullptr, "on_plugin_install_ok", ok_clicked_cb);
    callbacks_registered_ = true;
    spdlog::trace("[PluginInstallModal] Event callbacks registered");
}

// ============================================================================
// Lifecycle Hooks
// ============================================================================

void PluginInstallModal::on_show() {
    // Find widgets
    local_description_ = find_widget("local_description");
    remote_description_ = find_widget("remote_description");
    command_textarea_ = find_widget("command_textarea");
    local_button_row_ = find_widget("local_button_row");
    remote_button_row_ = find_widget("remote_button_row");
    result_button_row_ = find_widget("result_button_row");
    installing_container_ = find_widget("installing_container");
    result_container_ = find_widget("result_container");
    checkbox_container_ = find_widget("checkbox_container");
    dont_ask_checkbox_ = find_widget("dont_ask_checkbox");
    copy_feedback_ = find_widget("copy_feedback");

    // Determine mode based on installer
    is_local_mode_ = installer_ && installer_->is_local_moonraker();

    spdlog::info("[Plugin Install] Showing in {} mode", is_local_mode_ ? "LOCAL" : "REMOTE");

    if (is_local_mode_) {
        // LOCAL mode: Show install button
        if (local_description_)
            lv_obj_remove_flag(local_description_, LV_OBJ_FLAG_HIDDEN);
        if (remote_description_)
            lv_obj_add_flag(remote_description_, LV_OBJ_FLAG_HIDDEN);
        if (local_button_row_)
            lv_obj_remove_flag(local_button_row_, LV_OBJ_FLAG_HIDDEN);
        if (remote_button_row_)
            lv_obj_add_flag(remote_button_row_, LV_OBJ_FLAG_HIDDEN);
    } else {
        // REMOTE mode: Show curl command
        if (local_description_)
            lv_obj_add_flag(local_description_, LV_OBJ_FLAG_HIDDEN);
        if (remote_description_)
            lv_obj_remove_flag(remote_description_, LV_OBJ_FLAG_HIDDEN);
        if (local_button_row_)
            lv_obj_add_flag(local_button_row_, LV_OBJ_FLAG_HIDDEN);
        if (remote_button_row_)
            lv_obj_remove_flag(remote_button_row_, LV_OBJ_FLAG_HIDDEN);

        // Without a system clipboard Copy Command can only fail: the command text is the answer.
        if (lv_obj_t* copy_button = find_widget("btn_copy")) {
            if (os_clipboard_available())
                lv_obj_remove_flag(copy_button, LV_OBJ_FLAG_HIDDEN);
            else
                lv_obj_add_flag(copy_button, LV_OBJ_FLAG_HIDDEN);
        }

        // Populate the curl command
        if (command_textarea_ && installer_) {
            std::string cmd = installer_->get_remote_install_command();
            lv_textarea_set_text(command_textarea_, cmd.c_str());
        }

        // Reset copy feedback from previous show
        if (copy_feedback_) {
            lv_label_set_text(copy_feedback_, "");
            lv_obj_add_flag(copy_feedback_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    // Reopened while install.sh still runs: the result arrives here when it ends.
    if (install_running_) {
        show_installing_state();
    }

    // The firmware provides the plugin here, so the dialog explains that and
    // offers no install.
    if (installer_ && installer_->firmware_owns_plugin()) {
        spdlog::info("[Plugin Install] The firmware owns the plugin; no install offered");
        for (lv_obj_t* hide : {local_description_, remote_description_, local_button_row_,
                               remote_button_row_, checkbox_container_}) {
            if (hide)
                lv_obj_add_flag(hide, LV_OBJ_FLAG_HIDDEN);
        }
        if (lv_obj_t* firmware_description = find_widget("firmware_description"))
            lv_obj_remove_flag(firmware_description, LV_OBJ_FLAG_HIDDEN);
        if (result_button_row_)
            lv_obj_remove_flag(result_button_row_, LV_OBJ_FLAG_HIDDEN);
    }

    // Wire cancel button and set user_data for all buttons
    wire_cancel_button("btn_cancel");
    wire_cancel_button("btn_done");
    wire_ok_button("btn_ok");

    // Set active instance for static XML callbacks
    s_active_instance_ = this;
}

void PluginInstallModal::on_hide() {
    // Clear active instance
    s_active_instance_ = nullptr;

    // Clear widget references
    local_description_ = nullptr;
    remote_description_ = nullptr;
    command_textarea_ = nullptr;
    local_button_row_ = nullptr;
    remote_button_row_ = nullptr;
    result_button_row_ = nullptr;
    installing_container_ = nullptr;
    result_container_ = nullptr;
    checkbox_container_ = nullptr;
    dont_ask_checkbox_ = nullptr;
    copy_feedback_ = nullptr;
}

void PluginInstallModal::on_cancel() {
    check_dont_ask_preference();
    hide();
}

// ============================================================================
// UI State Management
// ============================================================================

void PluginInstallModal::show_installing_state() {
    // Hide all content except installing spinner
    if (local_description_)
        lv_obj_add_flag(local_description_, LV_OBJ_FLAG_HIDDEN);
    if (remote_description_)
        lv_obj_add_flag(remote_description_, LV_OBJ_FLAG_HIDDEN);
    if (local_button_row_)
        lv_obj_add_flag(local_button_row_, LV_OBJ_FLAG_HIDDEN);
    if (remote_button_row_)
        lv_obj_add_flag(remote_button_row_, LV_OBJ_FLAG_HIDDEN);
    if (checkbox_container_)
        lv_obj_add_flag(checkbox_container_, LV_OBJ_FLAG_HIDDEN);

    // Show installing container
    if (installing_container_)
        lv_obj_remove_flag(installing_container_, LV_OBJ_FLAG_HIDDEN);
}

void PluginInstallModal::show_result_state(bool success, const std::string& message) {
    // Hide installing spinner
    if (installing_container_)
        lv_obj_add_flag(installing_container_, LV_OBJ_FLAG_HIDDEN);

    // Show result container
    if (result_container_)
        lv_obj_remove_flag(result_container_, LV_OBJ_FLAG_HIDDEN);

    // Show OK button row
    if (result_button_row_)
        lv_obj_remove_flag(result_button_row_, LV_OBJ_FLAG_HIDDEN);

    // Update result content
    lv_obj_t* result_icon = find_widget("result_icon");
    lv_obj_t* result_title = find_widget("result_title");
    lv_obj_t* result_message = find_widget("result_message");

    if (success) {
        if (result_icon) {
            helix::ui::icon::set_source(result_icon, "check_circle");
            helix::ui::icon::set_variant(result_icon, "success");
        }
        if (result_title) {
            lv_label_set_text(result_title, lv_tr("Success!"));
        }
    } else {
        if (result_icon) {
            helix::ui::icon::set_source(result_icon, "alert_circle");
            helix::ui::icon::set_variant(result_icon, "danger");
        }
        if (result_title) {
            lv_label_set_text(result_title, lv_tr("Installation Failed"));
        }
    }

    if (result_message) {
        lv_label_set_text(result_message, message.c_str());
    }
}

void PluginInstallModal::check_dont_ask_preference() {
    if (dont_ask_checkbox_ && installer_) {
        bool checked = lv_obj_has_state(dont_ask_checkbox_, LV_STATE_CHECKED);
        if (checked) {
            spdlog::info("[Plugin Install] User selected 'Don't ask again'");
            installer_->set_install_declined();
        }
    }
}

// ============================================================================
// Button Handlers
// ============================================================================

void PluginInstallModal::on_install_clicked() {
    if (install_running_) {
        spdlog::debug("[Plugin Install] Install already running");
        return;
    }
    if (!installer_) {
        spdlog::error("[Plugin Install] No installer set");
        return;
    }

    if (job_gate_ && job_gate_()) {
        spdlog::info("[Plugin Install] Install refused: a job holds the machine");
        return;
    }

    spdlog::info("[Plugin Install] Starting local installation");
    show_installing_state();

    using Installer = helix::HelixPluginInstaller;
    const Installer::LocalInstallJob job = installer_->begin_local_install();
    if (job.script_path.empty()) {
        on_install_finished(job, {});
        return;
    }

    // install.sh blocks for up to its timeout, so it runs on a worker and the
    // outcome comes back to this thread.
    install_running_ = true;
    auto tok = install_lifetime_.token();
    auto work = [this, tok, job]() {
        const Installer::LocalInstallRun run = Installer::run_local_install(job);
        tok.defer("PluginInstall::finished", [this, job, run]() { on_install_finished(job, run); });
    };
    if (install_submitter_) {
        install_submitter_(std::move(work));
        return;
    }
    auto& executor = helix::http::HttpExecutor::slow();
    if (!executor.running()) {
        // A stopped pool drops the work, which would leave the dialog installing.
        Installer::LocalInstallRun not_started;
        not_started.failure.error = "no worker thread";
        on_install_finished(job, not_started);
        return;
    }
    executor.submit(std::move(work));
}

void PluginInstallModal::on_install_finished(
    const helix::HelixPluginInstaller::LocalInstallJob& job,
    const helix::HelixPluginInstaller::LocalInstallRun& run) {
    install_running_ = false;
    if (!installer_) {
        return;
    }
    const auto install_result = installer_->finish_local_install(job, run);

    spdlog::info("[Plugin Install] Installation {}: {}",
                 install_result.success ? "succeeded" : "failed", install_result.message);

    std::string message = install_result.message;
    ToastSeverity severity = install_result.success ? ToastSeverity::SUCCESS : ToastSeverity::ERROR;
    if (install_result.success) {
        // The dialog may have closed and a print started while install.sh ran.
        const bool job_holds = job_check_ && job_check_();
        if (job_holds) {
            spdlog::info("[Plugin Install] A job holds the machine; Moonraker is not restarted");
        }
        const bool restarting = !job_holds && moonraker_restarter_ && moonraker_restarter_();
        message = restarting ? lv_tr("Plugin installed successfully. Moonraker is restarting...")
                             : lv_tr("Restart Moonraker to finish the plugin change");
        if (!restarting) {
            severity = ToastSeverity::WARNING;
        }
    }

    if (is_visible()) {
        show_result_state(install_result.success, message);
        check_dont_ask_preference();
    } else {
        // Closed while install.sh ran: the dialog is gone, so the result is a toast.
        ToastManager::instance().show(severity, message.c_str(), 5000);
    }
}

void PluginInstallModal::on_copy_clicked() {
    if (!command_textarea_) {
        return;
    }

    // Get the command text
    const char* cmd = lv_textarea_get_text(command_textarea_);
    if (!cmd || strlen(cmd) == 0) {
        return;
    }

    spdlog::info("[Plugin Install] Copying command to clipboard");

#ifdef HELIX_DISPLAY_SDL
    // Use SDL's cross-platform clipboard API (safe, no shell injection)
    int result = SDL_SetClipboardText(cmd);

    if (copy_feedback_) {
        if (result == 0) {
            lv_label_set_text(copy_feedback_, lv_tr("Copied to clipboard!"));
            spdlog::debug("[Plugin Install] Command copied successfully");
        } else {
            lv_label_set_text(copy_feedback_, lv_tr("Copy failed - use SSH manually"));
            spdlog::warn("[Plugin Install] SDL clipboard failed: {}", SDL_GetError());
        }
        lv_obj_remove_flag(copy_feedback_, LV_OBJ_FLAG_HIDDEN);
    }
#else
    // No clipboard support on framebuffer displays
    if (copy_feedback_) {
        lv_label_set_text(copy_feedback_, lv_tr("Clipboard unavailable - use SSH"));
        lv_obj_remove_flag(copy_feedback_, LV_OBJ_FLAG_HIDDEN);
    }
    spdlog::info("[Plugin Install] Clipboard not available on this platform");
#endif
}

// ============================================================================
// Static Event Handlers
// ============================================================================

void PluginInstallModal::install_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PluginInstallModal] install_clicked_cb");

    if (s_active_instance_) {
        s_active_instance_->on_install_clicked();
    }

    LVGL_SAFE_EVENT_CB_END();
}

void PluginInstallModal::copy_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PluginInstallModal] copy_clicked_cb");

    if (s_active_instance_) {
        s_active_instance_->on_copy_clicked();
    }

    LVGL_SAFE_EVENT_CB_END();
}

void PluginInstallModal::cancel_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PluginInstallModal] cancel_clicked_cb");

    if (s_active_instance_) {
        s_active_instance_->on_cancel();
    }

    LVGL_SAFE_EVENT_CB_END();
}

void PluginInstallModal::ok_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PluginInstallModal] ok_clicked_cb");

    if (s_active_instance_) {
        s_active_instance_->on_ok();
    }

    LVGL_SAFE_EVENT_CB_END();
}

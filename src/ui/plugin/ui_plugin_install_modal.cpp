// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_plugin_install_modal.h"

#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_toast_manager.h"
#include "ui_utils.h"

#include "core/http_executor.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "i_moonraker_api.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "subject_managed_panel.h"
#include "system/usage_actions.h"
#include "text_clipboard.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#ifdef HELIX_DISPLAY_SDL
#include <SDL.h>
#endif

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

void PluginInstallModal::set_install_submitter(InstallSubmitter submitter) {
    install_submitter_ = std::move(submitter);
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

namespace {

/// What the dialog shows; plugin_install_modal.xml binds each part to its phases.
enum class Phase : int {
    LocalPrompt = 0,
    RemotePrompt = 1,
    Installing = 2,
    Succeeded = 3,
    Failed = 4,
    FirmwareManaged = 5
};

/// plugin_install_copy_result: which Copy Command outcome is shown, if any.
enum class CopyResult : int { Hidden = 0, Copied = 1, Failed = 2 };

// One set for the class: a single plugin dialog is on screen at a time, and
// each show() sets them afresh.
struct InstallSubjects {
    helix::Subject phase{};
    helix::Subject copy_result{};
    /// 1 where no system clipboard exists, so Copy Command is not offered.
    helix::Subject copy_hidden{};
    helix::Subject result_message{};
    char result_message_buf[256] = {};
    SubjectManager manager;
    bool initialized = false;
};

InstallSubjects& install_subjects() {
    static InstallSubjects s;
    return s;
}

void init_install_subjects() {
    auto& s = install_subjects();
    if (s.initialized) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(s.phase, static_cast<int>(Phase::LocalPrompt), "plugin_install_phase",
                           s.manager);
    UI_MANAGED_SUBJECT_INT(s.copy_result, static_cast<int>(CopyResult::Hidden),
                           "plugin_install_copy_result", s.manager);
    UI_MANAGED_SUBJECT_INT(s.copy_hidden, 0, "plugin_install_copy_hidden", s.manager);
    UI_MANAGED_SUBJECT_STRING(s.result_message, s.result_message_buf, "",
                              "plugin_install_result_message", s.manager);
    s.initialized = true;
    StaticSubjectRegistry::instance().register_deinit("PluginInstallModal", []() {
        auto& subjects = install_subjects();
        subjects.manager.deinit_all();
        subjects.initialized = false;
    });
}

void set_phase(Phase phase) {
    lv_subject_set_int(&install_subjects().phase, static_cast<int>(phase));
}

void set_copy_result(CopyResult result) {
    lv_subject_set_int(&install_subjects().copy_result, static_cast<int>(result));
}

} // namespace

// ============================================================================
// Constructor
// ============================================================================

PluginInstallModal::PluginInstallModal() {
    // Register callbacks and the dialog's subjects once before any modal is shown
    register_callbacks();
    init_install_subjects();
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
    dont_ask_checkbox_ = find_widget("dont_ask_checkbox");

    // Determine mode based on installer
    is_local_mode_ = installer_ && installer_->is_local_moonraker();
    const bool firmware_owned = installer_ && installer_->firmware_owns_plugin();

    spdlog::info("[Plugin Install] Showing in {} mode",
                 firmware_owned ? "FIRMWARE" : (is_local_mode_ ? "LOCAL" : "REMOTE"));

    if (firmware_owned) {
        // The result message belongs to an earlier install attempt.
        lv_subject_set_string(&install_subjects().result_message, "");
    }
    set_phase(firmware_owned ? Phase::FirmwareManaged
                             : (is_local_mode_ ? Phase::LocalPrompt : Phase::RemotePrompt));
    set_copy_result(CopyResult::Hidden);
    lv_subject_set_int(&install_subjects().copy_hidden,
                       helix::clipboard::os_clipboard_available() ? 0 : 1);

    // REMOTE mode shows the curl command to run over SSH
    command_.clear();
    if (!is_local_mode_ && installer_) {
        command_ = installer_->get_remote_install_command();
    }
    show_command_words();

    // Reopened while install.sh still runs: the result arrives here when it ends.
    if (install_running_) {
        show_installing_state();
    }

    // Wire cancel button and set user_data for all buttons
    wire_cancel_button("btn_cancel");
    wire_cancel_button("btn_done");
    wire_ok_button("btn_ok");
}

void PluginInstallModal::on_hide() {
    // Every close passes here, so the box is honoured however the dialog goes.
    if (installer_ && dont_ask_checkbox_ &&
        lv_obj_has_state(dont_ask_checkbox_, LV_STATE_CHECKED)) {
        spdlog::info("[Plugin Install] User selected 'Don't ask again'");
        installer_->set_install_declined();
    }

    // Clear widget references
    dont_ask_checkbox_ = nullptr;
}

void PluginInstallModal::on_cancel() {
    if (installer_) {
        installer_->snooze_install_prompt();
    }
    Modal::on_cancel();
}

void PluginInstallModal::on_dismissed() {
    // Tapping away is a Not Now. A programmatic close is no answer at all.
    if (installer_ && (close_reason_ == ModalCloseReason::BackdropTap ||
                       close_reason_ == ModalCloseReason::EscKey)) {
        installer_->snooze_install_prompt();
    }
}

// ============================================================================
// UI State Management
// ============================================================================

void PluginInstallModal::show_installing_state() {
    set_phase(Phase::Installing);
}

void PluginInstallModal::show_result_state(bool success, const std::string& message) {
    lv_subject_set_string(&install_subjects().result_message, message.c_str());
    set_phase(success ? Phase::Succeeded : Phase::Failed);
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
        helix::usage::count(helix::usage::Action::HelixPluginInstalled);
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
        // The dialog's subjects are gone once the registry deinitializes them at shutdown.
        if (install_subjects().initialized) {
            show_result_state(install_result.success, message);
        }
    } else {
        // Closed while install.sh ran: the dialog is gone, so the result is a toast.
        ToastManager::instance().show(severity, message.c_str(), 5000);
    }
    installer_->snooze_install_prompt();
}

// LVGL breaks a line at '-' as well as at spaces, so one label would split the
// command's "--" across two lines, which reads as "- -" to someone typing it.
// One label per word lets the row wrap only between words.
void PluginInstallModal::show_command_words() {
    lv_obj_t* words = find_widget("command_words");
    if (!words) {
        return;
    }
    helix::ui::safe_clean_children(words);
    size_t start = 0;
    while (start < command_.size()) {
        size_t end = command_.find(' ', start);
        if (end == std::string::npos) {
            end = command_.size();
        }
        if (end > start) {
            auto* word = static_cast<lv_obj_t*>(lv_xml_create(words, "text_small", nullptr));
            if (word) {
                lv_label_set_text(word, command_.substr(start, end - start).c_str());
                lv_obj_set_style_max_width(word, lv_pct(100), LV_PART_MAIN);
                // Body colour, not muted: this is text to read and type.
                lv_obj_set_style_text_color(word, theme_manager_get_color("text"), LV_PART_MAIN);
                // The gap between labels stands for the space between words.
                const lv_font_t* font = lv_obj_get_style_text_font(word, LV_PART_MAIN);
                lv_obj_set_style_pad_column(words, lv_font_get_glyph_width(font, ' ', 0),
                                            LV_PART_MAIN);
            }
        }
        start = end + 1;
    }
}

void PluginInstallModal::on_copy_clicked() {
    if (command_.empty()) {
        return;
    }
    const char* cmd = command_.c_str();

    spdlog::info("[Plugin Install] Copying command to clipboard");

#ifdef HELIX_DISPLAY_SDL
    if (helix::clipboard::os_clipboard_available()) {
        // SDL's cross-platform clipboard API: safe, no shell injection.
        if (SDL_SetClipboardText(cmd) == 0) {
            set_copy_result(CopyResult::Copied);
            spdlog::debug("[Plugin Install] Command copied successfully");
        } else {
            set_copy_result(CopyResult::Failed);
            spdlog::warn("[Plugin Install] SDL clipboard failed: {}", SDL_GetError());
        }
        return;
    }
#endif
    // No system clipboard: the button is hidden, and the command text is the answer.
    set_copy_result(CopyResult::Hidden);
}

// ============================================================================
// Static Event Handlers
// ============================================================================

void PluginInstallModal::install_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PluginInstallModal] install_clicked_cb");

    if (auto* self = Modal::from_event<PluginInstallModal>(e)) {
        self->on_install_clicked();
    }

    LVGL_SAFE_EVENT_CB_END();
}

void PluginInstallModal::copy_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PluginInstallModal] copy_clicked_cb");

    if (auto* self = Modal::from_event<PluginInstallModal>(e)) {
        self->on_copy_clicked();
    }

    LVGL_SAFE_EVENT_CB_END();
}

void PluginInstallModal::cancel_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PluginInstallModal] cancel_clicked_cb");

    if (auto* self = Modal::from_event<PluginInstallModal>(e)) {
        self->on_cancel();
    }

    LVGL_SAFE_EVENT_CB_END();
}

void PluginInstallModal::ok_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PluginInstallModal] ok_clicked_cb");

    if (auto* self = Modal::from_event<PluginInstallModal>(e)) {
        self->on_ok();
    }

    LVGL_SAFE_EVENT_CB_END();
}

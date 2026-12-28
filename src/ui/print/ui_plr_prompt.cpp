// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_plr_prompt.h"

#include "ui_error_reporting.h"
#include "ui_modal.h"
#include "ui_plr_wizard_overlay.h"
#include "ui_update_notify_modal.h"
#include "ui_widget_ref.h"

#include "app_globals.h"
#include "core/gcode_filename.h"
#include "core/update_queue.h"
#include "exception_policy.h"
#include "lvgl.h"
#include "moonraker_api.h"
#include "moonraker_error.h"
#include "plr_backend.h"
#include "plr_plugin_rpc.h"
#include "printer_state.h"
#include "standing_print_options.h"
#include "system/usage_actions.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <utility>

namespace helix::ui {

namespace {

/// The plan the currently-visible prompt will execute.
///
/// Module state rather than heap context on purpose: the modal is one-shot and
/// exclusive (only one recovery prompt can exist), the two button callbacks
/// capture only the borrowed IMoonrakerAPI*, and a backdrop/ESC dismissal fires
/// neither callback - so any per-show heap context would leak on that path.
/// A by-value plan whose std::strings own their storage sidesteps both problems
/// and keeps the resume authorization frozen at offer time.
// DECLARATIVE_OK: modal action payload, not UI state — nothing to bind a subject to.
PlrRecoveryPlan g_active_plan;

/// The offer or its Discard question, whichever is up, so a new offer replaces it.
WidgetRef g_dialog;

// Both button callbacks capture the borrowed IMoonrakerAPI* by pointer. The
// gcode error callback may arrive on the libhv WebSocket thread, so the coded
// message is extracted on that thread (pure string work) and the toast is
// bounced onto the main thread via queue_update — never capture widgets or
// `this` (there is no owning object; the modal is fire-and-forget).
//
// fail_fmt_tr is the ALREADY-TRANSLATED format string (lv_tr(...) called by
// the caller, at click time, with a literal). lv_tr(...) returns a
// static-lifetime pointer (same precedent as the button labels in
// show_plr_recovery_prompt()), so capturing it into the deferred lambda is
// safe. Translating at the call site rather than re-calling lv_tr() on a
// stored raw format string keeps the literal directly adjacent to lv_tr( in
// the source, which the translation sync tool's extractor requires to
// discover the key: lv_tr(variable) is invisible to it.
//
// log_tag must be a string LITERAL: it is captured by pointer into a callback
// that outlives this frame. Never pass plan.resume_gcode.c_str().
void run_recovery_gcode(IMoonrakerAPI* api, const std::string& gcode, const char* fail_fmt_tr,
                        const char* log_tag, uint32_t timeout_ms = 0, bool starts_job = false) {
    api->execute_gcode(
        gcode, [log_tag]() { spdlog::info("[PLR] {} accepted by firmware", log_tag); },
        [fail_fmt_tr, log_tag, starts_job](const MoonrakerError& err) {
            spdlog::error("[PLR] {} failed: {}", log_tag, err.message);
            if (starts_job && !err.is_transport_loss()) {
                helix::screen_start_ledger().withdraw_any();
            }
            helix::ui::queue_update("ui_plr_prompt::recovery_error", [fail_fmt_tr, err]() {
                // from_json_rpc already replaced any firmware error envelope
                // in the message with its text.
                NOTIFY_ERROR(fmt::runtime(fail_fmt_tr), err.localized_message());
            });
        },
        timeout_ms);
}

/// Report a discard/resume failure that arrived from a non-gcode (JSON-RPC)
/// path. Same thread discipline as run_recovery_gcode's error leg.
void report_action_error(const MoonrakerError& err, const char* fail_fmt_tr, const char* log_tag) {
    spdlog::error("[PLR] {} failed: {}", log_tag, err.message);
    helix::ui::queue_update("ui_plr_prompt::recovery_error", [fail_fmt_tr, err]() {
        NOTIFY_ERROR(fmt::runtime(fail_fmt_tr), err.localized_message());
    });
}

} // namespace

void run_plr_resume(IMoonrakerAPI* api, const helix::PlrRecoveryPlan& plan) {
    if (!api) {
        spdlog::error("[PLR] resume: api is null");
        return;
    }
    // Last line of defence for the probe-before-resume invariant. The prompt is
    // only ever shown with resume_allowed() true, so reaching this branch means
    // a caller bypassed evaluate_offer — refuse rather than send a command that
    // can crash the toolhead through a tall part.
    if (!plan.resume_allowed()) {
        spdlog::error("[PLR] resume REFUSED: no authorized recovery plan "
                      "(backend={}) — see docs/devel/POWER_LOSS_RECOVERY.md",
                      plr_backend_name(plan.backend));
        return;
    }
    if (!plan.resume_rpc.empty()) {
        // The plugin's resume moves the machine only after the wizard's
        // confirmations; Resume here just opens it.
        spdlog::info("[PLR] User chose Resume — opening the guided resume");
        helix::usage::count(helix::usage::Action::PlrRecoveryGuidedStarted);
        get_plr_wizard_overlay().open(api);
        return;
    }
    spdlog::info("[PLR] User chose Resume — running '{}'", plan.resume_gcode);
    helix::usage::count(helix::usage::Action::PlrRecoveryResumed);
    // kMacroTimeoutMs, not the 60s default: resume macros rebuild and replay
    // the interrupted job (Qidi's RESUME_INTERRUPTED rewrites the gcode via a
    // shell pipeline over the whole file before printing it), so a big file can
    // legitimately run past a minute. A timeout toast here would be a lie - the
    // firmware keeps executing the resume.
    // The resume starts a job the firmware's history adds: it is this screen's.
    helix::screen_start_ledger().note_any();
    run_recovery_gcode(api, plan.resume_gcode, lv_tr("Recovery failed: {}"), "Resume",
                       IMoonrakerAPI::kMacroTimeoutMs, /*starts_job=*/true);
}

void run_plr_discard(IMoonrakerAPI* api, const helix::PlrRecoveryPlan& plan) {
    if (!api) {
        spdlog::error("[PLR] discard: api is null");
        return;
    }
    if (!plan.discard_gcode.empty() || !plan.discard_rpc_method.empty()) {
        helix::usage::count(helix::usage::Action::PlrRecoveryDiscarded);
    }
    if (!plan.discard_gcode.empty()) {
        spdlog::info("[PLR] User chose Discard — running '{}'", plan.discard_gcode);
        run_recovery_gcode(api, plan.discard_gcode, lv_tr("Failed to discard recovery data: {}"),
                           "Discard");
    } else if (!plan.discard_rpc_method.empty()) {
        spdlog::info("[PLR] User chose Discard — calling '{}'", plan.discard_rpc_method);
        const char* fail_fmt = lv_tr("Failed to discard recovery data: {}");
        auto on_ok = []() { spdlog::info("[PLR] Discard accepted"); };
        auto on_error = [fail_fmt](const MoonrakerError& err) {
            report_action_error(err, fail_fmt, "Discard");
        };
        plr_rpc::discard_with_rpc(*api, plan, on_ok, on_error);
    } else {
        spdlog::warn("[PLR] discard: plan carries no discard action");
    }
}

std::string plr_prompt_body(const std::string& file_path, const char* with_file_fmt,
                            const char* generic_body) {
    const char* generic = generic_body ? generic_body : "";
    if (file_path.empty() || !with_file_fmt) {
        return generic;
    }
    std::string name = helix::gcode::get_job_display_name(file_path);
    if (name.empty()) {
        return generic;
    }
    // A mistranslated placeholder must never abort through the LVGL C dispatch
    // frame: the generic body stands in if formatting fails.
    std::string body = generic;
    helix::contain_exceptions("[PLR] Body format",
                              [&] { body = fmt::format(fmt::runtime(with_file_fmt), name); });
    return body;
}

PlrPromptStrings plr_prompt_strings(const helix::PlrRecoveryPlan& plan,
                                    const PlrPromptStrings& approximate,
                                    const PlrPromptStrings& standard) {
    return plan.resume_layer_approximate ? approximate : standard;
}

namespace {

void confirm_plr_discard(IMoonrakerAPI* api);

/// The offer for g_active_plan.
void show_offer_dialog(IMoonrakerAPI* api) {
    // Literals stay here (the translation extractor needs them lexically next to
    // lv_tr); only the choice between them is factored out, so it can be tested
    // without the XML engine. Rationale for the split copy: plr_prompt_strings().
    const PlrPromptStrings approximate{
        lv_tr("The printer lost power while printing {}. The resumed layer may not line up "
              "exactly."),
        lv_tr("The printer lost power during a print. The resumed layer may not line up "
              "exactly.")};
    const PlrPromptStrings standard{
        lv_tr("The printer lost power while printing {}. Resume where it left off?"),
        lv_tr("The printer lost power during a print. It can resume where it left off.")};

    const PlrPromptStrings chosen = plr_prompt_strings(g_active_plan, approximate, standard);
    std::string body =
        plr_prompt_body(g_active_plan.recovery_file, chosen.with_file, chosen.generic);

    ConfirmOptions opts;
    opts.on_cancel = [api] { confirm_plr_discard(api); };
    opts.cancel_text = lv_tr("Discard");

    // Resume = primary/confirm, Discard = secondary/cancel. modal_confirm closes
    // its own dialog on either button, and the callbacks capture the borrowed
    // `api` directly - no user_data to outlive anything. lv_tr(...) returns
    // static-lifetime strings, which the modal stores by pointer, so they must
    // outlive the modal (they do).
    lv_obj_t* dialog = modal_confirm(
        lv_tr("Resume interrupted print?"), body.c_str(), ModalSeverity::Info, lv_tr("Resume"),
        [api] { run_plr_resume(api, g_active_plan); }, opts);
    if (!dialog) {
        spdlog::error("[PLR] Failed to create recovery prompt modal");
        return;
    }

    g_dialog = dialog;
    spdlog::info("[PLR] Recovery prompt shown (backend={}, recovery_file='{}')",
                 plr_backend_name(g_active_plan.backend), g_active_plan.recovery_file);
}

/// A discarded print can never be resumed, so it asks once more; keeping it goes back to the offer.
void confirm_plr_discard(IMoonrakerAPI* api) {
    ConfirmOptions opts;
    opts.destructive = true;
    opts.cancel_text = lv_tr("Keep");
    opts.on_cancel = [api] { show_offer_dialog(api); };
    opts.on_dismiss = opts.on_cancel;
    g_dialog = modal_confirm(
        lv_tr("Discard this print?"), lv_tr("It can't be resumed later."), ModalSeverity::Warning,
        lv_tr("Discard print"), [api] { run_plr_discard(api, g_active_plan); }, opts);
}

} // namespace

bool plr_resume_on_screen() {
    return static_cast<bool>(g_dialog) || plr_wizard_open();
}

void show_plr_recovery_prompt(IMoonrakerAPI* api, const helix::PlrRecoveryPlan& plan) {
    if (!api) {
        spdlog::warn("[PLR] show_plr_recovery_prompt: api is null — skipping");
        return;
    }
    if (!plan.resume_allowed()) {
        // Showing a Resume button that must refuse is worse than showing
        // nothing. evaluate_offer already filters this; belt and braces.
        spdlog::warn("[PLR] show_plr_recovery_prompt: plan has no authorized resume — skipping");
        return;
    }

    if (g_dialog) {
        Modal::hide(g_dialog);
    }
    // It can be up already: both come shortly after the printer powers on.
    hide_update_notification();
    g_active_plan = plan;
    helix::usage::count(helix::usage::Action::PlrRecoveryOffered);
    show_offer_dialog(api);
}

} // namespace helix::ui

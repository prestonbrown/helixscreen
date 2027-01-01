// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "shutdown_widget.h"

#include "ui_callback_helpers.h"
#include "ui_event_safety.h"
#include "ui_shutdown_modal.h"
#include "ui_split_button.h"
#include "ui_toast_manager.h"

#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "display_backend.h"
#include "display_manager.h"
#include "host_identity.h"
#include "i_moonraker_api.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "platform_info.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "runtime_config.h"
#include "safety_settings_manager.h"
#include "system_power.h"

#include <spdlog/spdlog.h>

#include <cstring>
#include <memory>
#include <string>

namespace helix {

namespace {

// After a successful machine.shutdown/reboot, Moonraker replies OK but the
// OS-level shutdown can silently no-op on some firmwares (observed on SonicPad
// Jpe230 — logind.PowerOff returns without initiating the shutdown). If the
// WebSocket has reconnected within this window, the host is clearly still up.
constexpr uint32_t kVerificationWindowMs = 20000;

// The printer is named, not pointed to: a printer switch inside the window destroys the API
// the command went through.
struct VerifyCtx {
    std::string printer_id;
    bool is_reboot;
};

std::string active_printer_id() {
    const Config* config = Config::get_instance();
    return config ? config->get_active_printer_id() : std::string();
}

void verify_host_down_timer_cb(lv_timer_t* timer) {
    std::unique_ptr<VerifyCtx> ctx(static_cast<VerifyCtx*>(lv_timer_get_user_data(timer)));

    const IMoonrakerAPI* api = get_moonraker_api();
    if (!ctx || !api || !api->is_connected() || active_printer_id() != ctx->printer_id) {
        return;
    }

    const char* action = ctx->is_reboot ? "reboot" : "shutdown";
    spdlog::warn("[ShutdownDialog] Host still reachable {}s after {} — {} silently failed",
                 kVerificationWindowMs / 1000, action, action);

    const char* msg = ctx->is_reboot ? lv_tr("Reboot failed — host is still reachable")
                                     : lv_tr("Shutdown failed — host is still reachable");
    ToastManager::instance().show(ToastSeverity::ERROR, msg, 6000);
}

// Invoked from Moonraker WebSocket (background) thread. Creating an lv_timer
// is not thread-safe, so hop to the main thread via queue_update.
void schedule_host_down_verification(const std::string& printer_id, bool is_reboot) {
    helix::ui::queue_update("ShutdownDialog::verify", [printer_id, is_reboot]() {
        auto* ctx = new VerifyCtx{printer_id, is_reboot};
        lv_timer_set_repeat_count(
            lv_timer_create(verify_host_down_timer_cb, kVerificationWindowMs, ctx), 1);
    });
}

// Walk up from the clicked button to the view root stamped in
// ShutdownModal::on_show(), then read the user_data pointer set there.
// LVGL XML appends an instance suffix to view names (e.g. "shutdown_modal_#0"),
// so we match the prefix and require the next char be the suffix delimiter or end.
//
// `lv_event_get_current_target_obj(e)` returns the listener-attached object —
// for an XML <event_cb> registered on <ui_split_button>, that's the split
// button itself. We don't depend on which descendant emitted the event; the
// walk-up only needs to reach the named view-root ancestor (per L069).
ShutdownModal* find_shutdown_modal(lv_event_t* e) {
    constexpr const char* kViewName = "shutdown_modal";
    constexpr size_t kViewNameLen = 14;
    lv_obj_t* obj = lv_event_get_current_target_obj(e);
    while (obj) {
        const char* name = lv_obj_get_name(obj);
        if (name && std::strncmp(name, kViewName, kViewNameLen) == 0 &&
            (name[kViewNameLen] == '\0' || name[kViewNameLen] == '_')) {
            return static_cast<ShutdownModal*>(lv_obj_get_user_data(obj));
        }
        obj = lv_obj_get_parent(obj);
    }
    return nullptr;
}

// Action helpers
//
// Free functions so any caller of show_shutdown_dialog() (home-panel widget,
// AdvancedPanel power rows) gets the same printer/screen/both behavior —
// including the dual-host async ordering for "both shutdown" / "both reboot",
// where the local SystemPower call is deferred until the printer-side ack.

// Moonraker error callbacks arrive on the WebSocket thread; SystemPower's
// std::system() call and the fallback's logging belong on the main thread,
// matching the tok.defer() hop the "both" flows already use.
void queue_machine_power_failure(const MoonrakerError& err, bool is_reboot,
                                 bool allow_local_fallback) {
    const std::string message = err.message;
    helix::ui::queue_update("ShutdownDialog::power_failed",
                            [message, is_reboot, allow_local_fallback]() {
                                helix::handle_machine_power_failure(
                                    message, is_reboot, allow_local_fallback,
                                    [is_reboot]() { return invoke_local_power(is_reboot); });
                            });
}

// @p allow_local_fallback is set only when Moonraker runs on this same host —
// see handle_machine_power_failure().
void execute_printer_shutdown(IMoonrakerAPI* api, bool allow_local_fallback = false) {
    if (!api)
        return;
    spdlog::info("[ShutdownDialog] Executing machine shutdown");
    api->machine_shutdown(
        [printer_id = active_printer_id()]() {
            spdlog::info("[ShutdownDialog] Machine shutdown command sent successfully");
            schedule_host_down_verification(printer_id, /*is_reboot=*/false);
        },
        [allow_local_fallback](const MoonrakerError& err) {
            queue_machine_power_failure(err, /*is_reboot=*/false, allow_local_fallback);
        });
}

void execute_printer_reboot(IMoonrakerAPI* api, bool allow_local_fallback = false) {
    if (!api)
        return;
    spdlog::info("[ShutdownDialog] Executing machine reboot");
    api->machine_reboot(
        [printer_id = active_printer_id()]() {
            spdlog::info("[ShutdownDialog] Machine reboot command sent successfully");
            schedule_host_down_verification(printer_id, /*is_reboot=*/true);
        },
        [allow_local_fallback](const MoonrakerError& err) {
            queue_machine_power_failure(err, /*is_reboot=*/true, allow_local_fallback);
        });
}

void execute_screen_power(bool is_reboot) {
    spdlog::info("[ShutdownDialog] Executing local screen {}", is_reboot ? "reboot" : "shutdown");
    const PowerResult result = invoke_local_power(is_reboot);
    if (const char* msg = screen_power_failure_message(result, is_reboot)) {
        ToastManager::instance().show(ToastSeverity::ERROR, msg, 6000);
    }
}

// Single-scope local power: on a same-host screen this host IS the printer,
// so a failure reads as the machine's, not the screen's. A connected Moonraker
// gets the request next, since the host verdict can be wrong (a container
// without /run/systemd, a localhost tunnel to another machine).
void execute_host_power(IMoonrakerAPI* api, bool is_reboot) {
    spdlog::info("[ShutdownDialog] Executing local {} of this host",
                 is_reboot ? "reboot" : "shutdown");
    const PowerResult result = invoke_local_power(is_reboot);
    switch (host_power_follow_up(result, api && api->is_connected())) {
    case HostPowerFollowUp::Done:
        break;
    case HostPowerFollowUp::RetryViaMoonraker:
        spdlog::info("[ShutdownDialog] Local {} failed — asking Moonraker",
                     is_reboot ? "reboot" : "shutdown");
        if (is_reboot) {
            execute_printer_reboot(api);
        } else {
            execute_printer_shutdown(api);
        }
        break;
    case HostPowerFollowUp::Toast:
        ToastManager::instance().show(ToastSeverity::ERROR,
                                      machine_power_failure_message(result, is_reboot), 6000);
        break;
    }
}

void execute_screen_shutdown() {
    execute_screen_power(/*is_reboot=*/false);
}

void execute_screen_reboot() {
    execute_screen_power(/*is_reboot=*/true);
}

// "Both" flows wait for the Moonraker ack before invoking SystemPower locally
// — otherwise the local kernel can SIGTERM us before libhv flushes the queued
// WS frame, leaving the printer up. Fire screen on both success AND error:
// the user said "Both", so we power down the screen even if the printer side
// reported a failure.
void execute_both_shutdown(IMoonrakerAPI* api, AsyncLifetimeGuard& lifetime) {
    if (!api)
        return;
    spdlog::info("[ShutdownDialog] Executing both shutdown — printer first, screen on ack");
    auto tok = lifetime.token();
    api->machine_shutdown(
        [tok, printer_id = active_printer_id()]() {
            spdlog::info("[ShutdownDialog] Printer shutdown ack'd — now shutting down screen");
            schedule_host_down_verification(printer_id, /*is_reboot=*/false);
            tok.defer([]() { execute_screen_shutdown(); });
        },
        [tok](const MoonrakerError& err) {
            spdlog::error(
                "[ShutdownDialog] Printer shutdown failed: {} — proceeding with screen anyway",
                err.message);
            helix::ui::run_on_main("ShutdownDialog::shutdown_failed", []() {
                ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Shutdown failed"), 6000);
            });
            tok.defer([]() { execute_screen_shutdown(); });
        });
}

void execute_both_reboot(IMoonrakerAPI* api, AsyncLifetimeGuard& lifetime) {
    if (!api)
        return;
    spdlog::info("[ShutdownDialog] Executing both reboot — printer first, screen on ack");
    auto tok = lifetime.token();
    api->machine_reboot(
        [tok, printer_id = active_printer_id()]() {
            spdlog::info("[ShutdownDialog] Printer reboot ack'd — now rebooting screen");
            schedule_host_down_verification(printer_id, /*is_reboot=*/true);
            tok.defer([]() { execute_screen_reboot(); });
        },
        [tok](const MoonrakerError& err) {
            spdlog::error(
                "[ShutdownDialog] Printer reboot failed: {} — proceeding with screen anyway",
                err.message);
            helix::ui::run_on_main("ShutdownDialog::reboot_failed", []() {
                ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Reboot failed"), 6000);
            });
            tok.defer([]() { execute_screen_reboot(); });
        });
}

// Fire the dual-scope action for @p scope, as the split buttons and a
// confirmation-free request both do.
void fire_scoped(ShutdownModal& m, ShutdownScope scope, bool is_reboot) {
    switch (scope) {
    case ShutdownScope::Both:
        is_reboot ? m.fire_both_reboot() : m.fire_both_shutdown();
        break;
    case ShutdownScope::Printer:
        is_reboot ? m.fire_printer_reboot() : m.fire_printer_shutdown();
        break;
    case ShutdownScope::Screen:
        is_reboot ? m.fire_screen_reboot() : m.fire_screen_shutdown();
        break;
    }
}

// Split-button dispatchers (dual-scope mode). The split button's selected
// dropdown index encodes the scope (ShutdownScope).
void on_split_clicked(lv_event_t* e, bool is_reboot) {
    auto* m = find_shutdown_modal(e);
    lv_obj_t* sb = lv_event_get_current_target_obj(e);
    if (!m || !sb)
        return;
    fire_scoped(*m, static_cast<ShutdownScope>(ui_split_button_get_selected(sb)), is_reboot);
}

void on_restart_split_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[ShutdownModal] restart_split");
    on_split_clicked(e, /*is_reboot=*/true);
    LVGL_SAFE_EVENT_CB_END();
}
void on_shutdown_split_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[ShutdownModal] shutdown_split");
    on_split_clicked(e, /*is_reboot=*/false);
    LVGL_SAFE_EVENT_CB_END();
}

} // namespace

PowerResult invoke_local_power(bool is_reboot) {
    // Backstop behind plan_shutdown_dialog's PrinterOnly mode.
    if (!helix::platform_screen_power_supported()) {
        spdlog::warn("[ShutdownDialog] This platform cannot {} its own host",
                     is_reboot ? "reboot" : "shut down");
        return PowerResult::Failed;
    }
    if (auto* rc = get_runtime_config(); rc && rc->test_mode) {
        spdlog::warn("[ShutdownDialog] TEST MODE: skipping SystemPower::{}_local() — "
                     "would have {} the dev host",
                     is_reboot ? "reboot" : "shutdown", is_reboot ? "rebooted" : "powered off");
        ToastManager::instance().show(
            ToastSeverity::INFO,
            is_reboot ? "TEST: would reboot screen" : "TEST: would shut down screen", 4000);
        return PowerResult::Dispatched;
    }

    auto* dm = DisplayManager::instance();
    return power_then_hold_black(
        [is_reboot]() {
            return is_reboot ? helix::SystemPower::reboot_local()
                             : helix::SystemPower::shutdown_local();
        },
        [dm]() {
            if (dm) {
                dm->hold_flush_for_power_off();
            }
        },
        [dm]() {
            if (dm && dm->backend()) {
                dm->backend()->clear_framebuffer(0xFF000000);
            }
        });
}

void register_shutdown_widget() {
    register_widget_factory("shutdown", [](const std::string& instance_id) {
        auto* api = PanelWidgetManager::instance().shared_resource<IMoonrakerAPI>();
        return std::make_unique<ShutdownWidget>(instance_id, api);
    });

    // Register XML event callback at startup (before any XML is parsed)
    register_xml_callbacks({
        {"shutdown_clicked_cb", ShutdownWidget::shutdown_clicked_cb},
        // Single-scope mode uses these two directly (XML modal_button_row callbacks
        // in the ref_value=0 button row). Dual-scope dispatches via the split-button
        // callbacks below.
        {"on_shutdown_printer_clicked",
         [](lv_event_t* e) {
             if (auto* m = find_shutdown_modal(e))
                 m->fire_printer_shutdown();
         }},
        {"on_reboot_printer_clicked",
         [](lv_event_t* e) {
             if (auto* m = find_shutdown_modal(e))
                 m->fire_printer_reboot();
         }},
        {"on_restart_split_clicked", on_restart_split_clicked},
        {"on_shutdown_split_clicked", on_shutdown_split_clicked},
    });
}

ShutdownWidget::ShutdownWidget(const std::string& instance_id, IMoonrakerAPI* api)
    : TiledPanelWidget(instance_id, TileSizing::Content{"", "", "Shutdown", false}), api_(api) {}

ShutdownWidget::~ShutdownWidget() {
    detach();
}

void ShutdownWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;

    install_delete_hook(widget_obj_);
}

void ShutdownWidget::detach() {
    lifetime_.invalidate();
    uninstall_delete_hook();

    if (shutdown_modal_.is_visible()) {
        shutdown_modal_.hide();
    }

    widget_obj_ = nullptr;
    parent_screen_ = nullptr;
}

void ShutdownWidget::on_hooked_root_deleted() {
    // Runs inside LVGL's delete event: pointer drops and guard expiry only.
    // The modal is deliberately left alone — it lives on the modal layer rather
    // than in this tile tree, so it is still alive here and hiding it needs a
    // non-delete context. detach() still runs later and does that.
    lifetime_.invalidate();
    widget_obj_ = nullptr;
    parent_screen_ = nullptr;
}

void ShutdownWidget::handle_click() {
    spdlog::info("[ShutdownWidget] Shutdown button clicked");
    show_shutdown_dialog(api_, shutdown_modal_, lifetime_, lv_screen_active());
}

PowerResult handle_machine_power_failure(const std::string& err_message, bool is_reboot,
                                         bool allow_local_fallback,
                                         const std::function<PowerResult()>& local_action) {
    const char* action = is_reboot ? "reboot" : "shutdown";
    spdlog::error("[ShutdownDialog] Machine {} failed: {}", action, err_message);

    PowerResult local_result = PowerResult::Failed;
    if (allow_local_fallback && local_action) {
        // Moonraker is on this host, so its machine.reboot and our local power
        // action mean the same thing. Moonraker's `provider: none` path shells
        // out to sudo/systemctl, which non-systemd firmwares don't have;
        // SystemPower falls through to busybox /sbin/reboot, which they do.
        spdlog::info("[ShutdownDialog] Moonraker cannot {} this host — falling back to SystemPower",
                     action);
        local_result = local_action();
        if (local_result == PowerResult::Dispatched) {
            return local_result;
        }
        spdlog::error("[ShutdownDialog] Local {} fallback also failed", action);
    }

    ToastManager::instance().show(ToastSeverity::ERROR,
                                  machine_power_failure_message(local_result, is_reboot), 6000);
    return local_result;
}

const char* machine_power_failure_message(PowerResult local_result, bool is_reboot) {
    switch (local_result) {
    case PowerResult::Dispatched:
        return nullptr;
    case PowerResult::NotAuthorized:
        return screen_power_failure_message(local_result, is_reboot);
    case PowerResult::Failed:
        break;
    }
    return is_reboot ? lv_tr("Reboot failed") : lv_tr("Shutdown failed");
}

const char* screen_power_failure_message(PowerResult result, bool is_reboot) {
    switch (result) {
    case PowerResult::Dispatched:
        return nullptr;
    case PowerResult::NotAuthorized:
        return lv_tr(
            "Screen is not permitted to shut down or reboot. Restart HelixScreen to fix it.");
    case PowerResult::Failed:
        break;
    }
    return is_reboot ? lv_tr("Screen reboot failed") : lv_tr("Screen shutdown failed");
}

PowerResult power_then_hold_black(const std::function<PowerResult()>& power,
                                  const std::function<void()>& stop_drawing,
                                  const std::function<void()>& clear) {
    const PowerResult result = power();
    if (result == PowerResult::Dispatched) {
        stop_drawing();
        clear();
    }
    return result;
}

HostPowerFollowUp host_power_follow_up(PowerResult local_result, bool api_connected) {
    if (local_result == PowerResult::Dispatched) {
        return HostPowerFollowUp::Done;
    }
    return api_connected ? HostPowerFollowUp::RetryViaMoonraker : HostPowerFollowUp::Toast;
}

ShutdownDialogPlan plan_shutdown_dialog(bool api_connected, bool live_moonraker_remote,
                                        bool configured_host_same, bool this_host_runs_systemd,
                                        bool screen_power_supported) {
    if (!screen_power_supported) {
        return {ShutdownDialogMode::PrinterOnly, ShutdownScope::Printer};
    }
    const bool same_host = api_connected ? !live_moonraker_remote : configured_host_same;
    if (!same_host) {
        return {ShutdownDialogMode::Dual, ShutdownScope::Screen};
    }
    return {api_connected && this_host_runs_systemd ? ShutdownDialogMode::SingleViaMoonraker
                                                    : ShutdownDialogMode::SingleViaLocalPower,
            ShutdownScope::Screen};
}

PowerDecision decide_power_request(PowerIntent intent, bool require_confirmation,
                                   const ShutdownDialogPlan& plan, PowerTarget target,
                                   PowerJobState job) {
    const bool dual = plan.mode == ShutdownDialogMode::Dual;
    ShutdownScope scope = plan.dual_default;
    if (dual && target == PowerTarget::Printer) {
        scope = ShutdownScope::Printer;
    } else if (dual && target == PowerTarget::Screen) {
        scope = ShutdownScope::Screen;
    }
    // A printer-only screen has one scope, so Ask is settled too. A stored
    // This screen target names a device it cannot power, so that one asks.
    const bool printer_only = plan.mode == ShutdownDialogMode::PrinterOnly;
    const bool scope_settled =
        printer_only ? target != PowerTarget::Screen : !dual || target != PowerTarget::Ask;
    const bool run_now = intent != PowerIntent::Choose && !require_confirmation &&
                         job == PowerJobState::Idle && scope_settled;
    return {run_now, scope, job == PowerJobState::Unknown};
}

bool power_job_active() {
    return lv_subject_get_int(
               get_printer_state().print_state().get_machine_motion_blocked_subject()) != 0;
}

bool power_job_state_known() {
    auto& ps = get_printer_state();
    return lv_subject_get_int(ps.network_state().get_printer_connection_state_subject()) ==
               static_cast<int>(ConnectionState::CONNECTED) &&
           lv_subject_get_int(ps.network_state().get_klippy_state_subject()) ==
               static_cast<int>(KlippyState::READY) &&
           ps.print_state().print_stats_received();
}

PowerJobState classify_power_job(bool job_state_known, bool job_active) {
    if (!job_state_known) {
        return PowerJobState::Unknown;
    }
    return job_active ? PowerJobState::Active : PowerJobState::Idle;
}

void show_shutdown_dialog(IMoonrakerAPI* api, ShutdownModal& modal, AsyncLifetimeGuard& lifetime,
                          lv_obj_t* parent_screen, PowerIntent intent) {
    if (!api) {
        spdlog::warn("[ShutdownDialog] No API available");
        return;
    }

    Config* cfg = Config::get_instance();
    const std::string host = cfg->get<std::string>(cfg->df() + "moonraker_host", "localhost");
    const bool connected = api->is_connected();
    const ShutdownDialogPlan plan =
        plan_shutdown_dialog(connected, get_printer_state().is_moonraker_remote(),
                             helix::is_moonraker_on_same_host(host), helix::host_runs_systemd(),
                             helix::platform_screen_power_supported());
    const auto& safety = SafetySettingsManager::instance();
    const PowerDecision decision = decide_power_request(
        intent, safety.get_power_require_confirmation(), plan, safety.get_power_target(),
        classify_power_job(power_job_state_known(), power_job_active()));
    switch (plan.mode) {
    case ShutdownDialogMode::SingleViaMoonraker:
        // Moonraker's machine.shutdown brings the whole device down. Moonraker
        // with `provider: none` answers it by shelling out to sudo, which a
        // host without passwordless sudo refuses. Pass allow_local_fallback so
        // a rejected RPC retries through SystemPower instead of dead-ending in
        // a toast.
        modal.set_single_callbacks(
            [api]() { execute_printer_shutdown(api, /*allow_local_fallback=*/true); },
            [api]() { execute_printer_reboot(api, /*allow_local_fallback=*/true); });
        break;
    case ShutdownDialogMode::SingleViaLocalPower:
        // Moonraker is down (Klipper failed to boot, or a screen-only setup with
        // the local Moonraker disabled), or this host has no systemd, where
        // Moonraker's machine.reboot/shutdown always fails. Either way this host
        // is the printer, and SystemPower powers it directly.
        if (connected) {
            spdlog::info("[ShutdownDialog] Host does not run systemd — Moonraker cannot power "
                         "it; using local SystemPower");
        } else {
            spdlog::info(
                "[ShutdownDialog] Moonraker not connected — using local SystemPower fallback");
        }
        modal.set_single_callbacks([api]() { execute_host_power(api, /*is_reboot=*/false); },
                                   [api]() { execute_host_power(api, /*is_reboot=*/true); });
        break;
    case ShutdownDialogMode::PrinterOnly:
        // This screen cannot power its own host, so both buttons go to the
        // printer's Moonraker with no local fallback.
        modal.set_printer_only_callbacks([api]() { execute_printer_shutdown(api); },
                                         [api]() { execute_printer_reboot(api); });
        break;
    case ShutdownDialogMode::Dual:
        modal.set_dual_callbacks(
            [api, &lifetime]() { execute_both_shutdown(api, lifetime); },
            [api, &lifetime]() { execute_both_reboot(api, lifetime); },
            [api]() { execute_printer_shutdown(api); }, [api]() { execute_printer_reboot(api); },
            []() { execute_screen_shutdown(); }, []() { execute_screen_reboot(); }, decision.scope);
        break;
    }

    modal.set_status_unknown(decision.warn_status_unknown);
    modal.show(parent_screen);

    if (decision.run_now) {
        const bool is_reboot = intent == PowerIntent::Reboot;
        spdlog::info("[ShutdownDialog] Confirmation off in settings, {} at once",
                     is_reboot ? "rebooting" : "shutting down");
        if (plan.mode == ShutdownDialogMode::Dual) {
            fire_scoped(modal, decision.scope, is_reboot);
        } else if (is_reboot) {
            modal.fire_printer_reboot();
        } else {
            modal.fire_printer_shutdown();
        }
    }
}

void ShutdownWidget::shutdown_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[ShutdownWidget] shutdown_clicked_cb");
    auto* self = panel_widget_from_event<ShutdownWidget>(e);
    if (self) {
        self->record_interaction();
        self->handle_click();
    }
    LVGL_SAFE_EVENT_CB_END();
}

} // namespace helix

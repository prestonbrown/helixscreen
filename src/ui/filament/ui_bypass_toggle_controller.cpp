// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_bypass_toggle_controller.h"

#include "ui_error_reporting.h"
#include "ui_unclaimed_toolhead_modal.h"

#include "ams_bypass_policy.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "lvgl.h"
#include "notice.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

BypassToggleController::~BypassToggleController() {
    cancel_pending();
}

namespace {

/// The static half of "may this machine's bypass be driven at all", toasting the
/// refusal. bypass_toggle_offered() is the rule; both the disable path in
/// toggle() and the enable path in begin_engage() ask it here so neither can
/// answer it differently from the surfaces that decide whether to draw a toggle.
bool bypass_toggle_allowed(const AmsSystemInfo& info) {
    if (helix::bypass_toggle_offered(helix::bypass_available_for(info),
                                     info.has_hardware_bypass_sensor)) {
        return true;
    }
    // Only the sensor case can realistically be reached: a machine with no
    // bypass at all draws no toggle to press.
    NOTIFY_WARNING(lv_tr("Bypass controlled by sensor"));
    spdlog::warn("[BypassToggle] Blocked — bypass not drivable on this machine");
    return false;
}

/// Whether the chain unloads before enabling, asked the same way to arm it and
/// to settle it: a loaded lane in the published state, or a head the backend
/// itself reads as holding filament (load_unloads_toolhead_now()), which is the
/// reading a backend's enable_bypass() refuses on where the two differ.
bool unload_first(const AmsSystemInfo& info, const AmsBackend& backend) {
    const bool chaining = backend.allows_implicit_chaining();
    return should_unload_before_bypass(info, chaining) ||
           (chaining && backend.load_unloads_toolhead_now());
}

} // namespace

void BypassToggleController::toggle() {
    spdlog::info("[BypassToggle] Toggle requested");

    // Print guard — fully disabled while a job owns the toolhead. Asked of the
    // lifecycle, not print_stats.state: Preparing counts (a paused print still
    // has filament staged mid-path, and a host-side pre-start block is actively
    // homing and probing). The tile's own binding in panel_widget_bypass.xml
    // greys it on the same subject; this is the handler half of the same guard.
    const PrintState state = get_printer_state().print_state().get_print_lifecycle();
    if (job_holds_machine(state)) {
        NOTIFY_WARNING(lv_tr("Bypass cannot be changed while printing"));
        spdlog::info("[BypassToggle] Refused — print active ({})", static_cast<int>(state));
        return;
    }

    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        NOTIFY_WARNING(lv_tr("Multi-Filament System not available"));
        return;
    }

    if (!bypass_toggle_allowed(backend->get_system_info())) {
        return;
    }

    if (pending_bypass_enable_ && pending_expired(backend->get_system_info())) {
        spdlog::warn("[BypassToggle] Unload before bypass never finished; starting over");
        cancel_pending();
    }
    if (pending_bypass_enable_ || command_in_flight(*backend)) {
        spdlog::info("[BypassToggle] Ignored — a bypass change is still in flight");
        NOTIFY_INFO(lv_tr("Bypass is still changing"));
        return;
    }

    if (backend->is_bypass_active()) {
        AmsError error = backend->disable_bypass();
        if (error.result == AmsResult::SUCCESS) {
            mark_in_flight(true);
            NOTIFY_INFO(lv_tr("Bypass disabled"));
        }
        if (error.result != AmsResult::SUCCESS) {
            helix::ui::notify_ams_error(error, lv_tr("Bypass toggle failed"));
        }
        return;
    }

    begin_engage();
}

void BypassToggleController::ensure_engaged_then(std::function<void()> on_ready) {
    AmsBackend* backend = AmsState::instance().get_backend();
    if (backend && backend->is_bypass_active()) {
        // Already on the bypass path: nothing to arm, and nothing to wait for.
        if (on_ready) {
            on_ready();
        }
        return;
    }

    // Armed before begin_engage() because an enable that succeeds without an
    // unload settles inside that call and fires the continuation from there.
    on_ready_ = std::move(on_ready);
    if (!begin_engage()) {
        // Either a guard refused (already toasted) or the unload chain is now
        // running, and poll_pending_engage() owns the continuation from here.
        // Only the refusal case needs clearing, and it is the one where the
        // chain is not armed.
        if (!pending_bypass_enable_) {
            on_ready_ = nullptr;
        }
    }
}

bool BypassToggleController::begin_engage() {
    // Print guard — see toggle(). Repeated here rather than hoisted because
    // ensure_engaged_then() reaches this path without going through toggle().
    const PrintState state = get_printer_state().print_state().get_print_lifecycle();
    if (job_holds_machine(state)) {
        NOTIFY_WARNING(lv_tr("Bypass cannot be changed while printing"));
        spdlog::info("[BypassToggle] Refused — print active ({})", static_cast<int>(state));
        return false;
    }

    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        NOTIFY_WARNING(lv_tr("Multi-Filament System not available"));
        return false;
    }

    AmsSystemInfo info = backend->get_system_info();
    if (!bypass_toggle_allowed(info)) {
        return false;
    }

    // #1229 chaining discipline — unload first when the backend allows implicit
    // chaining, then enable once poll_pending_engage() sees the lane clear.
    if (unload_first(info, *backend)) {
        spdlog::info("[BypassToggle] Unloading slot {} before enabling bypass", info.current_slot);
        pending_bypass_enable_ = true;
        pending_since_ = lv_tick_get();
        arm_expiry_timer();
        // Subscribe BEFORE starting the unload: a backend that finishes inside
        // the dispatch emits its events from there, and the sync those queue is
        // the revision bump that settles the chain.
        arm_backend_observer();
        AmsError error = backend->unload_active_filament();
        if (error.result != AmsResult::SUCCESS) {
            cancel_pending();
            helix::ui::notify_ams_error(error);
            return false;
        }
        NOTIFY_INFO(lv_tr("Unloading before bypass..."));
        return false;
    }
    return enable_now(backend);
}

bool BypassToggleController::enable_now(AmsBackend* backend) {
    AmsError error = backend->enable_bypass();
    if (error.result == AmsResult::SUCCESS) {
        mark_in_flight(false);
        NOTIFY_INFO(lv_tr("Bypass enabled"));
        fire_on_ready();
        return true;
    }
    helix::ui::notify_ams_error(error, lv_tr("Bypass failed"));
    on_ready_ = nullptr;
    return false;
}

void BypassToggleController::mark_in_flight(bool was_active) {
    in_flight_ = true;
    in_flight_from_ = was_active;
    in_flight_since_ = lv_tick_get();
}

bool BypassToggleController::pending_expired(const AmsSystemInfo& info) {
    if (info.is_busy()) {
        pending_since_ = lv_tick_get();
        return false;
    }
    return lv_tick_elaps(pending_since_) >= kPendingChainMs;
}

bool BypassToggleController::command_in_flight(const AmsBackend& backend) const {
    return in_flight_ && backend.is_bypass_active() == in_flight_from_ &&
           lv_tick_elaps(in_flight_since_) < kInFlightMs;
}

void BypassToggleController::fire_on_ready() {
    // Moved out before the call: the continuation dispatches a filament op that
    // can re-enter this controller, and a still-armed slot would run twice.
    auto ready = std::move(on_ready_);
    on_ready_ = nullptr;
    if (ready) {
        ready();
    }
}

bool BypassToggleController::poll_pending_engage() {
    if (!pending_bypass_enable_) {
        return false;
    }
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        // The backend the chain was armed against is gone; nothing can settle it.
        cancel_pending();
        return true;
    }
    const AmsSystemInfo info = backend->get_system_info();
    if (info.action == AmsAction::ERROR) {
        // The chain is armed by the unload we started, so whichever way that
        // unload ends has to disarm it: a chain left armed settles on the next
        // unrelated unload and enables bypass nobody asked for.
        spdlog::warn("[BypassToggle] Unload failed — cancelling pending bypass enable");
        cancel_pending();
        return true;
    }
    // Idle past the expiry with the lane still loaded is an unload that failed
    // without an ERROR; a lane that clears later belongs to some other unload.
    if (pending_expired(info)) {
        spdlog::warn("[BypassToggle] Unload before bypass never finished; giving it up");
        cancel_pending();
        return true;
    }
    // The same question begin_engage() asked to arm the chain. Still true means
    // the lane the unload has to clear is still loaded — including the window
    // before the dispatched op has started, which is why a bare "backend is
    // idle" test cannot settle the chain on its own — or that the head still
    // reads loaded after the unload's ack, until the sensor frame that clears
    // it bumps the revision again.
    if (info.is_busy() || unload_first(info, *backend)) {
        return false;
    }
    // Cleared before the enable: enable_now() fires the continuation, which can
    // re-enter this controller, and a still-armed chain would settle twice.
    pending_bypass_enable_ = false;
    disarm_backend_observer();
    spdlog::info("[BypassToggle] Lane clear — enabling bypass");
    enable_now(backend);
    return true;
}

void BypassToggleController::cancel_pending() {
    pending_bypass_enable_ = false;
    // The continuation belongs to the chain being abandoned. Leaving it armed
    // would run it against whatever the NEXT engage settles on.
    on_ready_ = nullptr;
    disarm_backend_observer();
    expiry_timer_.reset();
}

void BypassToggleController::arm_expiry_timer() {
    // `this` outlives the timer: expiry_timer_ neuters it on reset and on
    // destruction, and cancel_pending() resets it.
    lv_timer_t* t = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<BypassToggleController*>(lv_timer_get_user_data(timer));
            self->expiry_timer_.release(); // repeat_count 1: LVGL frees it
            if (self->pending_bypass_enable_ && !self->poll_pending_engage()) {
                self->arm_expiry_timer(); // still busy: look again later
            }
        },
        kPendingChainMs, this);
    lv_timer_set_repeat_count(t, 1);
    expiry_timer_.reset(t);
}

void BypassToggleController::arm_backend_observer() {
    if (backend_observer_) {
        return;
    }
    auto& ams = AmsState::instance();
    lv_subject_t* subject = ams.get_ams_data_revision_subject();
    if (!subject) {
        return;
    }
    // ams_data_revision rather than ams_action: it is bumped after every
    // backend-event sync, so it notifies even when the state the sync read is
    // identical to the last one. The value itself is ignored — the handler
    // re-reads the backend.
    //
    // observe<int> defers the handler through queue_update(), so the
    // guard mutation on settle never runs inside lv_subject_notify (issue #82
    // discipline). AmsState subjects fire on the main thread.
    backend_observer_ = observe<int>(
        subject, this, [](BypassToggleController* self, int) { self->poll_pending_engage(); },
        ams.get_subjects_lifetime());
}

void BypassToggleController::disarm_backend_observer() {
    // [L085] reset(), never release(): the observer must come off the
    // subject so a settled controller is not pinged forever.
    backend_observer_.reset();
}

namespace {

// Here rather than in the modal's own file: this file is linked on every
// target, and a registration in a file nothing names is dropped by the
// firmware's archive.
const UiRequestRegistration s_unclaimed_toolhead_offer{
    UiRequestKind::OfferUnclaimedToolheadAsBypass,
    [](const UiRequest&) { UnclaimedToolheadModal::offer(); }};
const UiRequestRegistration s_unclaimed_toolhead_dismiss{
    UiRequestKind::DismissUnclaimedToolheadPrompt,
    [](const UiRequest&) { UnclaimedToolheadModal::dismiss(); }};

} // namespace

} // namespace helix::ui

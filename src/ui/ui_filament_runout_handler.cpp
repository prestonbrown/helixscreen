// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_filament_runout_handler.h"

#include "ui_resume_dispatch.h"
#include "ui_unload_lane_choice.h"
#include "ui_update_queue.h"

#include "ams_backend.h"
#include "ams_error.h"
#include "ams_state.h"
#include "app_globals.h"
#include "display_numbering.h"
#include "filament_op_dispatch.h"
#include "filament_op_execute.h"
#include "filament_sensor_manager.h"
#include "i_moonraker_api.h"
#include "non_filament_pause.h"
#include "observer_factory.h"
#include "print_control_buttons.h"
#include "print_lifecycle_state.h" // For PrintState enum
#include "printer_print_state.h"
#include "printer_state.h"
#include "runout_surface_ownership.h"
#include "runtime_config.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <lvgl.h>

namespace helix::ui {

// ============================================================================
// FilamentRunoutHandler Implementation
// ============================================================================

FilamentRunoutHandler::FilamentRunoutHandler(IMoonrakerAPI* api) : api_(api) {
    // A pause's other cause can arrive after the pause did, by which time the
    // guidance may already be up for it.
    helix::non_filament_pause::add_listener(this, [this]() {
        if (runout_modal_.is_visible()) {
            spdlog::info("[FilamentRunoutHandler] Pause has a non-filament cause - closing "
                         "runout guidance");
            hide_runout_guidance_modal();
        }
    });
    spdlog::debug("[FilamentRunoutHandler] Constructed");
}

FilamentRunoutHandler::~FilamentRunoutHandler() {
    helix::non_filament_pause::remove_listener(this);
    // lifetime_ destructor calls invalidate() automatically
    spdlog::trace("[FilamentRunoutHandler] Destroyed");
}

// ============================================================================
// State Transition Handler
// ============================================================================

void FilamentRunoutHandler::on_print_state_changed(::PrintState old_state, ::PrintState new_state) {
    (void)old_state;

    // Check for runout condition when entering Paused state
    if (new_state == ::PrintState::Paused) {
        check_and_show_runout_guidance();
    }

    // Reset runout modal flag and hide modal on print resume or end
    if (new_state == ::PrintState::Printing || new_state == ::PrintState::Idle ||
        new_state == ::PrintState::Complete || new_state == ::PrintState::Cancelled ||
        new_state == ::PrintState::Error) {
        backend_fault_timer_.reset();
        runout_modal_shown_for_pause_ = false;
        runout_lane_ = -1;
        user_took_manual_action_ = false;
        hide_runout_guidance_modal();
    }
}

// ============================================================================
// Runout Detection and Modal Display
// ============================================================================

void FilamentRunoutHandler::check_and_show_runout_guidance() {
    // Only show once per pause event
    if (runout_modal_shown_for_pause_) {
        return;
    }

    // Skip if AMS/MMU present and not forced (runout during swaps is normal)
    const auto gate = get_runtime_config()->runout_modal_gate();
    if (gate == RuntimeConfig::RunoutModalGate::Suppress) {
        return;
    }

    // A pause something else already explains (a print-defect detection) is
    // not a runout, whatever an idle lane's sensor reads.
    if (helix::non_filament_pause::explained()) {
        spdlog::info("[FilamentRunoutHandler] Pause has a non-filament cause - no runout guidance");
        return;
    }

    auto& sensor_mgr = helix::FilamentSensorManager::instance();

    // Check if a runout sensor on a LOADED lane shows no filament. Use
    // has_real_runout() so an intentionally-empty AMS lane (e.g. head 1 left
    // unloaded for a multi-color print) doesn't pop guidance when the print is
    // paused for an unrelated reason. A loaded lane that lost filament still
    // counts.
    if (const auto lane = sensor_mgr.real_runout_lane()) {
        if (gate == RuntimeConfig::RunoutModalGate::AwaitBackendFault &&
            !backend_runout_fault_overdue()) {
            return;
        }
        // The lane the runout came from names the head Load and Unload act on,
        // even after the user's new spool clears the sensor.
        runout_lane_ = *lane;
        // A runout during pause always asks the user; nothing recovers on its
        // own. A lane sensor reporting filament does not prove it reached the
        // extruder gear (the Snapmaker assist motor stops a few inches short
        // of the toolhead), and firmware load macros (AUTO_FEEDING /
        // MANUAL_FEEDING) no-op outside an active print, so an automatic
        // recovery would air-print. The modal's Resume goes through
        // backend->prepare_for_resume.
        spdlog::info(
            "[FilamentRunoutHandler] Runout detected during pause - showing guidance modal");
        show_runout_guidance_modal();
        runout_modal_shown_for_pause_ = true;
    }
}

bool FilamentRunoutHandler::backend_runout_fault_overdue() {
    namespace ro = helix::runout_ownership;
    const auto facts = ro::current_facts(get_printer_state().print_state().pause_sample_tick());
    switch (ro::decide(facts)) {
    case ro::Surface::Backend:
        spdlog::debug("[FilamentRunoutHandler] The filament system's runout fault is on "
                      "screen - no guidance");
        return false;
    case ro::Surface::AwaitBackend: {
        const uint32_t wait_ms = ro::recheck_in_ms(facts);
        spdlog::debug("[FilamentRunoutHandler] Waiting {} ms for the filament system's own "
                      "runout fault",
                      wait_ms);
        lv_timer_t* timer = lv_timer_create(
            [](lv_timer_t* t) {
                auto* self = static_cast<FilamentRunoutHandler*>(lv_timer_get_user_data(t));
                // A one-shot timer deletes itself after this callback.
                self->backend_fault_timer_.release();
                self->check_and_show_runout_guidance();
            },
            wait_ms, this);
        lv_timer_set_repeat_count(timer, 1);
        backend_fault_timer_.reset(timer);
        return false;
    }
    case ro::Surface::Ours:
        spdlog::info("[FilamentRunoutHandler] No runout fault from the filament system within "
                     "{} ms of the pause - showing guidance",
                     facts.grace_ms);
        return true;
    }
    return false;
}

void FilamentRunoutHandler::show_runout_guidance_modal() {
    if (runout_modal_.is_visible()) {
        // Already showing
        return;
    }

    end_guidance();

    // Fresh modal: re-arm the sensor-driven auto-close. Any in-dialog
    // Load/Unload/Purge will set this true to suppress auto-close.
    user_took_manual_action_ = false;
    // Re-arm the auto-close latch (#991): the observer must observe a confirmed
    // runout (value==1) on THIS modal before a clear (value==0) can auto-close,
    // so the observer's initial read / startup-grace transient cannot close it.
    runout_confirmed_active_ = false;

    spdlog::info("[FilamentRunoutHandler] Showing runout guidance modal");

    // This one IS a warning — say so rather than inheriting whatever the last
    // surface to show this dialog left behind (the home tile's advisory tap
    // otherwise latches the neutral icon on for the rest of the session).
    runout_modal_.set_advisory(false);

    // Capability-aware layout: backends that feed filament to the nozzle as part
    // of resume (e.g. Snapmaker U1's AUTO_FEEDING) present Resume as the primary
    // action and demote manual Load/Unload/Purge. Set on the main thread (show
    // happens on the main thread), so a direct subject set is safe here.
    {
        AmsBackend* backend = AmsState::instance().get_backend();
        const int slot = runout_lane_ >= 0 ? runout_lane_
                         : backend         ? backend->get_current_slot()
                                           : -1;
        const auto reload =
            backend ? backend->runout_reload(backend->head_for_slot(slot).value_or(slot))
                    : AmsBackend::RunoutReload::Load;
        const bool autofeed = reload == AmsBackend::RunoutReload::OnResume;
        const bool by_hand = reload == AmsBackend::RunoutReload::ByHand;
        // The other heads of such a backend load on Resume, so this one says how it differs.
        if (by_hand || (!autofeed && backend && backend->recovers_filament_on_resume())) {
            runout_modal_.set_manual_reload_guidance(fmt::format(
                "{}: {}", active_slot_head_name_label(*backend, slot),
                by_hand ? lv_tr("Push filament into the toolhead by hand, then tap Resume.")
                        : lv_tr("Load filament to the toolhead, then tap Resume.")));
        }
        // A hand push clears the sensor while the user still needs Purge and Resume.
        user_took_manual_action_ = by_hand;
        autofeed_context_ = autofeed;
        runout_modal_.set_autofeed_capable(autofeed);
        spdlog::debug("[FilamentRunoutHandler] Runout dialog autofeed_capable={}", autofeed);

        // Gate Resume on first-gate (port) filament presence (#991). On auto-feed
        // backends Resume is disabled until filament is present at the active
        // tool's PORT sensor (AmsState::active_tool_port_present, fed from
        // port_sensor_filament_present_ — NOT the toolhead motion sensor, which
        // stays "runout" until extrusion). On non-auto-feed backends the gate is
        // never applied: clear the block and skip the observer.
        if (autofeed) {
            // Seed the block from the current port value so a stale spool gates
            // immediately on show, then keep it in sync via the observer.
            int present =
                lv_subject_get_int(AmsState::instance().get_active_tool_port_present_subject());
            port_was_empty_ = present == 0 ||
                              backend->feeder_refilled(backend->head_for_slot(slot).value_or(slot));
            publish_refill_guidance(present == 0);
            runout_modal_.set_resume_blocked(present == 0);
            // AmsState frees the subject in deinit_subjects(); hold its lifetime.
            port_present_observer_ = helix::ui::observe<int>(
                AmsState::instance().get_active_tool_port_present_subject(), this,
                [](FilamentRunoutHandler* self, int port_present) {
                    // Only gate while still on an auto-feed runout modal.
                    if (!self->autofeed_context_)
                        return;
                    if (!self->runout_modal_.is_visible())
                        return;
                    self->port_was_empty_ = self->port_was_empty_ || port_present == 0;
                    self->publish_refill_guidance(port_present == 0);
                    self->runout_modal_.set_resume_blocked(port_present == 0);
                },
                AmsState::instance().get_subjects_lifetime());
        } else {
            runout_modal_.set_resume_blocked(false);
        }
    }

    // Capture token for async callback safety
    auto token = lifetime_.token();

    // Configure callbacks for the six options
    runout_modal_.set_on_load_filament([this, token]() {
        // #991 diagnostic: the Load press was observed to close the modal but
        // perform no action. Log entry + token state BEFORE the guard so the
        // next on-device repro disambiguates "callback never ran" vs
        // "token expired and swallowed the action".
        spdlog::info("[FilamentRunoutHandler] Load callback entered (token expired={})",
                     token.expired());
        if (token.expired())
            return;
        user_took_manual_action_ = true; // keep dialog open; suppress auto-close
        dispatch_load();
    });

    runout_modal_.set_on_resume([this, token]() {
        if (token.expired())
            return;

        // No client-side filament-present gate here. The previous
        // has_any_runout() check used the encoder-based motion sensor, which
        // only flips back to "present" after actual extrusion happens — so on
        // a tool-changer like the Snapmaker U1, where the user reloads a spool
        // at the buffer/port and the buffer auto-feeds to within a few inches
        // of the toolhead, the sensor stays in runout state until Klipper's
        // RESUME chain extrudes. Gating on the sensor refused legitimate user
        // intent ("Insert filament before resuming" while a fresh spool was
        // sitting in the buffer). Trust Klipper to enforce — INNER_RESUME has
        // its own CHECK_FILAMENT_RUNOUT, and any rejection now surfaces as a
        // single contextual error toast via the suppress_auto_toast path.

        spdlog::info("[FilamentRunoutHandler] User chose to resume print after runout");

        // Route through the SAME path as the panel's primary Resume button so
        // both buttons produce identical behavior (#991): pending-action UI +
        // start_pending_action(Resuming) + the shared prepare_for_resume →
        // Resume dispatch with clear-on-failure. request_resume() does the
        // macro-empty check and the dispatch itself, so we don't duplicate it
        // here. The AMS backend still gets its prepare_for_resume recovery
        // chance via dispatch_prepared_resume.
        PrintControlButtons::instance().request_resume();
    });

    runout_modal_.set_on_cancel_print([this, token]() {
        if (token.expired())
            return;

        spdlog::info("[FilamentRunoutHandler] User chose to cancel print after runout");
        // Shared with the home Filament tile's paused modal, which offers the
        // same button. Raises the same confirmation the Stop button does and
        // sends nothing until the user accepts, like every other cancel
        // affordance on the printer.
        //
        // This dialog stays up behind the confirmation so declining returns to
        // it; closing it is the confirmed path's job. Without that the decline
        // stranded the user: check_and_show_runout_guidance() will not re-show
        // until runout_modal_shown_for_pause_ clears on a print-state change.
        helix::ui::dispatch_cancel_print(api_, "[FilamentRunoutHandler]", [this, token]() {
            if (token.expired())
                return;
            hide_runout_guidance_modal();
        });
    });

    runout_modal_.set_on_unload_filament([this, token]() {
        if (token.expired())
            return;
        user_took_manual_action_ = true; // in-dialog action suppresses auto-close
        dispatch_unload();
    });

    runout_modal_.set_on_purge([this, token]() {
        if (token.expired())
            return;
        user_took_manual_action_ = true; // in-dialog action suppresses auto-close
        dispatch_purge();
    });

    // Whatever closes the dialog (a button, ESC, the backdrop), the state behind it
    // goes with it: the subjects it drives are shared with every other runout dialog.
    runout_modal_.set_on_hidden([this, token]() {
        if (token.expired())
            return;
        end_guidance();
    });

    runout_modal_.set_on_ok_dismiss([token]() {
        if (token.expired())
            return;
        spdlog::info("[FilamentRunoutHandler] User dismissed runout modal (idle mode)");
        // Just hide the modal - no action needed
    });

    // The pause waits on the user; a sleeping screen or a screensaver would hide it.
    if (wake_) {
        wake_();
    }
    if (!runout_modal_.show(lv_screen_active())) {
        spdlog::error("[FilamentRunoutHandler] Failed to create runout guidance modal");
        return;
    }

    // Auto-close when the runout resolves EXTERNALLY. get_any_runout_subject() is
    // int: 1=runout, 0=clear. observe<int> fires its INITIAL read the moment
    // it's installed and again on every change — and the sensor can momentarily
    // read 0 during its startup-grace window (e.g. right after a UI restart),
    // which must not close the modal (#991). Guards, in order:
    //   - value==1: latch a confirmed active runout for THIS modal (never closes)
    //   - startup-grace window: ignore (sensor not yet stabilized)
    //   - require runout_confirmed_active_: only a genuine confirmed runout→clear
    //     transition observed while this modal is up may auto-close
    //   - !user_took_manual_action_: user managing it in-dialog suppresses close
    // observe<int> defers to the main thread; hiding here mirrors the
    // existing on_print_state_changed close path (precedent-safe).
    runout_cleared_observer_ = helix::ui::observe<int>(
        helix::FilamentSensorManager::instance().get_any_runout_subject(), this,
        [](FilamentRunoutHandler* self, int any_runout) {
            if (any_runout != 0) {
                // Confirmed active runout while the modal is up — arm auto-close.
                self->runout_confirmed_active_ = true;
                return;
            }
            // value == 0 (clear): only close on a genuine confirmed runout→clear.
            if (helix::FilamentSensorManager::instance().is_in_startup_grace_period()) {
                // Transient 0 during sensor stabilization — not a real resolution.
                return;
            }
            if (!self->runout_confirmed_active_)
                return; // never saw a confirmed runout
            if (self->user_took_manual_action_)
                return; // user is managing it in-dialog
            if (!self->runout_modal_.is_visible())
                return;
            spdlog::info(
                "[FilamentRunoutHandler] Runout cleared externally — auto-closing guidance modal");
            self->hide_runout_guidance_modal();
        },
        helix::FilamentSensorManager::instance().subjects_lifetime());
}

// ============================================================================
// Load Dispatch
// ============================================================================

void FilamentRunoutHandler::dispatch_load() {
    spdlog::info("[FilamentRunoutHandler] User chose to load filament after runout");

    // The shared three-tier ladder (AMS backend, then the configured
    // LOAD_FILAMENT macro, then raw gcode), which heats the nozzle first when it
    // needs it. It dispatches in place: navigating would tear this dialog out
    // from under the user mid-runout.
    AmsBackend* backend = AmsState::instance().get_backend();
    // The runout names its head; there is no slot picker under a runout dialog.
    const int slot = helix::ui::runout_target_slot(backend, runout_lane_, /*load=*/true);
    helix::ui::execute_filament_load(backend, slot, "[FilamentRunoutHandler]");
}

// ============================================================================
// Unload Dispatch
// ============================================================================

void FilamentRunoutHandler::dispatch_unload() {
    spdlog::info("[FilamentRunoutHandler] User chose to unload filament after runout");

    AmsBackend* backend = AmsState::instance().get_backend();

    // The runout names its head; there is no slot picker under a runout dialog.
    const int slot = helix::ui::runout_target_slot(backend, runout_lane_, /*load=*/false);

    // A backend that cannot name the lane in the toolhead asks first, the same
    // question the Filament panel and the sidebar ask.
    if (slot < 0) {
        lv_obj_t* dialog = runout_modal_.dialog();
        helix::ui::FilamentOpSurface surface;
        surface.log_tag = "[FilamentRunoutHandler]";
        if (helix::ui::ask_lane_then_unload(
                backend, dialog ? lv_obj_find_by_name(dialog, "btn_unload_filament") : nullptr,
                surface, lifetime_.token())) {
            return;
        }
    }

    // unload_target_is_loaded()'s is_current_slot arm is the whole reason this
    // button works at all here: a runout clears the lane's own sensor while
    // filament is still at the head, and #1199 deliberately keeps Unload
    // reachable in exactly that state (#995).
    bool loaded = false;
    if (backend) {
        loaded = helix::ui::unload_target_is_loaded(
            slot, backend->slot_is_actively_loaded(slot),
            backend->slot_has_filament_at_toolhead(slot),
            /*is_current_slot=*/true, backend->get_system_info().filament_loaded,
            backend->toolhead_filament_unaccounted().value_or(false));
    }

    helix::ui::execute_filament_unload(backend, slot, loaded, "[FilamentRunoutHandler]");
}

// ============================================================================
// Purge Dispatch
// ============================================================================

void FilamentRunoutHandler::dispatch_purge() {
    spdlog::info("[FilamentRunoutHandler] User chose to purge after runout");
    // Same shared two-tier ladder (configured PURGE macro, then raw gcode) the
    // home Filament tile uses.
    helix::ui::execute_filament_purge("[FilamentRunoutHandler]");
}

void FilamentRunoutHandler::hide_modal() {
    hide_runout_guidance_modal();
}

void FilamentRunoutHandler::publish_refill_guidance(bool port_empty) {
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return;
    }
    const int slot = runout_lane_ >= 0 ? runout_lane_ : backend->get_current_slot();
    if (slot < 0) {
        return;
    }
    const std::string feeder = AmsErrorHelper::position_label(backend->lane_noun_for(slot), slot);
    if (port_empty) {
        runout_modal_.set_refill_guidance(
            fmt::format(fmt::runtime(lv_tr("{0} is out of filament. Push new filament into {1}, "
                                           "then tap Load & Resume.")),
                        active_slot_head_name_label(*backend, slot), feeder),
            /*refilled=*/false);
        return;
    }
    runout_modal_.set_refill_guidance(
        fmt::format(fmt::runtime(lv_tr("{} has filament again. Tap Load & Resume to load it and "
                                       "continue the print.")),
                    feeder),
        /*refilled=*/port_was_empty_);
}

void FilamentRunoutHandler::hide_runout_guidance_modal() {
    if (runout_modal_.is_visible()) {
        spdlog::debug("[FilamentRunoutHandler] Hiding runout guidance modal");
        // Its on_hidden hook runs end_guidance().
        runout_modal_.hide();
    }
    end_guidance();
}

void FilamentRunoutHandler::end_guidance() {
    // Stop observing the runout-cleared subject so it doesn't linger across pauses.
    runout_cleared_observer_.reset();
    // Stop gating Resume; clear the block so a future non-auto-feed modal starts
    // ungated (the subject is component-scoped and persists across show/hide).
    port_present_observer_.reset();
    autofeed_context_ = false;
    port_was_empty_ = false;
    runout_modal_.set_resume_blocked(false);
    runout_modal_.set_manual_reload_guidance({});
    // The home tile shows this dialog too, with Load, Unload and Purge.
    runout_modal_.set_autofeed_capable(false);
}

} // namespace helix::ui

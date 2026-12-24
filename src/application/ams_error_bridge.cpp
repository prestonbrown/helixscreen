// SPDX-License-Identifier: GPL-3.0-or-later
#include "ams_error_bridge.h"

#include "ui_error_reporting.h"
#include "ui_panel_ams.h"

#include "ams_state.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "fault_surface_correlation.h"
#include "lvgl.h"
#include "post_op_cooldown_manager.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace helix {

AmsErrorBridge::~AmsErrorBridge() {
    presenter_.set_reopen_check(nullptr);
}

AmsErrorBridge::AmsErrorBridge(helix::ui::RecoveryModalPresenter& presenter)
    : presenter_(presenter) {}

void AmsErrorBridge::start() {
    // A parked fault reopens with the actions it has now, or not at all.
    presenter_.set_reopen_check([this] {
        refresh_shown_lane_actions(/*final_read=*/true);
        return presenter_.is_parked();
    });
    // One-shot: Application calls this once. Re-calling would reinstall the
    // observer while leaving prev_action_/presented_ stale — don't.
    action_observer_ = helix::ui::observe<int>(
        AmsState::instance().get_ams_action_subject(), this,
        [](AmsErrorBridge* self, int action) { self->on_action_changed(action); },
        AmsState::instance().get_subjects_lifetime());

    // Re-consult current_error() when the operation detail moves while the
    // action is still ERROR. Without this, a fault whose text changes while
    // AmsAction stays ERROR never re-presents and the user keeps reading the
    // first message. present() dedups on (detail, action-set), so a detail
    // change that does not move current_error() is absorbed as a no-op.
    detail_observer_ = helix::ui::observe<const char*>(
        AmsState::instance().get_ams_action_detail_subject(), this,
        [](AmsErrorBridge* self, const char* detail) { self->on_detail_changed(detail); },
        AmsState::instance().get_subjects_lifetime());

    // Backend data landing can raise a fault on its own: INDX's stop record
    // can arrive after the pause and its reason have already been seen.
    data_revision_observer_ = helix::ui::observe<int>(
        AmsState::instance().get_ams_data_revision_subject(), this,
        [](AmsErrorBridge* self, int) { self->evaluate_current_error_with_cause(); },
        AmsState::instance().get_subjects_lifetime());

    auto& printer = get_printer_state();
    // RAW_PRINT_STATE_OK: the printer's own pause is what a filament fault
    // stops the print with.
    print_state_observer_ = helix::ui::observe<int>(
        printer.print_state().get_print_state_enum_subject(), this,
        [](AmsErrorBridge* self, int) { self->evaluate_current_error_with_cause(); },
        printer.get_subjects_lifetime());
    stop_reason_observer_ = helix::ui::observe<const char*>(
        printer.print_state().get_print_stop_reason_subject(), this,
        [](AmsErrorBridge* self, const char*) { self->evaluate_current_error_with_cause(); },
        printer.get_subjects_lifetime());
}

namespace {

bool print_paused() {
    // RAW_PRINT_STATE_OK: see the print-state observer in AmsErrorBridge::start().
    return get_printer_state().print_state().get_print_job_state() == PrintJobState::PAUSED;
}

} // namespace

bool AmsErrorBridge::shown_fault_still_stands() const {
    const helix::ErrorEvent* shown = presenter_.shown_fault();
    if (shown == nullptr) {
        return false;
    }
    // The same fault by source and code: its cause text can change under it.
    return AmsState::instance().standing_fault_for(*shown).has_value();
}

void AmsErrorBridge::apply_to_shown(const helix::ErrorEvent& ev) {
    if (presenter_.is_parked()) {
        presenter_.refresh_parked(ev);
    } else {
        presenter_.present(ev);
    }
}

void AmsErrorBridge::refresh_shown_lane_actions(bool final_read) {
    // Seen standing at least once: from here its end is the end of its cause.
    if (presenter_.shown_fault() != nullptr && shown_fault_still_stands()) {
        presenter_.note_stood();
    }
    // A fault the user left behind its toast ends with its cause, like one on screen,
    // whoever raised it.
    const bool parked_missing =
        presenter_.is_parked() && presenter_.has_stood() && !shown_fault_still_stands();
    parked_missing_ = parked_missing ? parked_missing_ + 1 : 0;
    // One gap in the backend's reports does not end a fault; two in a row do.
    if (parked_missing && (final_read || parked_missing_ >= 2)) {
        parked_missing_ = 0;
        spdlog::debug("[AmsErrorBridge] ending the parked fault (it no longer stands)");
        presenter_.dismiss();
        presented_ = false;
        held_past_edge_ = false;
        return;
    }
    if (held_past_edge_ && !shown_fault_still_stands()) {
        held_past_edge_ = false;
        if (presenter_.is_visible()) {
            spdlog::debug("[AmsErrorBridge] dismissing error modal (the held fault cleared)");
            presenter_.dismiss();
        }
        presented_ = false;
        return;
    }
    const helix::ErrorEvent* shown = presenter_.shown_fault();
    if (shown == nullptr) {
        return;
    }
    if (held_past_edge_) {
        // Nothing else re-presents a held fault, so it takes the standing
        // copy's words here.
        if (const auto standing = AmsState::instance().standing_fault_for(*shown);
            standing && standing->detail != shown->detail) {
            apply_to_shown(*standing);
            return;
        }
    }
    helix::ErrorEvent next = *shown;
    auto& actions = next.recovery_actions;
    const auto size_before = actions.size();
    // A button the standing fault has stopped offering goes: its unit may no
    // longer answer (IUnitLink), and a tap would send the stored G-code anyway.
    if (const auto standing = AmsState::instance().standing_fault_for(*shown)) {
        actions.erase(std::remove_if(actions.begin(), actions.end(),
                                     [&standing](const helix::RecoveryAction& a) {
                                         return std::none_of(standing->recovery_actions.begin(),
                                                             standing->recovery_actions.end(),
                                                             [&a](const helix::RecoveryAction& b) {
                                                                 return b.gcode == a.gcode;
                                                             });
                                     }),
                      actions.end());
    }
    if (!get_printer_state().is_paused()) {
        actions.erase(
            std::remove_if(actions.begin(), actions.end(),
                           [](const helix::RecoveryAction& a) { return a.requires_paused; }),
            actions.end());
    } else if (const auto* backend = AmsState::instance().get_backend();
               backend != nullptr && !shown->code.empty()) {
        // The same fault by its code, whatever text either copy carries: the
        // standing copy's detail can be the raw console line held as its cause.
        const auto standing = AmsState::instance().standing_fault();
        if (standing && standing->code == shown->code) {
            const int named = backend->lane_named_in(shown->raw_detail.empty() ? shown->detail
                                                                               : shown->raw_detail);
            std::vector<helix::RecoveryAction> added;
            for (const auto& a : standing->recovery_actions) {
                const bool present_already = std::any_of(
                    actions.begin(), actions.end(),
                    [&a](const helix::RecoveryAction& b) { return b.gcode == a.gcode; });
                if (a.acts_on_lane >= 0 && a.acts_on_lane == named && !present_already) {
                    added.push_back(a);
                }
            }
            actions.insert(actions.begin(), added.begin(), added.end());
        }
    }
    if (actions.size() != size_before) {
        apply_to_shown(next);
    }
}

void AmsErrorBridge::evaluate_current_error_with_cause() {
    auto& ams = AmsState::instance();
    ams.refresh_fault_cause();
    refresh_shown_lane_actions();
    const auto ev = ams.standing_fault();
    // Outside a pause the ERROR edge in on_action_changed() raises the fault, so
    // only the pause counts here.
    const StandingFaultStep step =
        fault_trigger_.update(ev.has_value(), print_paused(),
                              /*printing=*/true, !ams.fault_cause().empty());
    // A fault the user closed stays closed when its cause arrives.
    if (step == StandingFaultStep::None ||
        (step == StandingFaultStep::Explain && !presenter_.is_visible())) {
        return;
    }
    // GcodeErrorRouter can have raised the same `!!` already.
    if (fault_surface_correlation::was_recently_surfaced(ev->detail)) {
        return;
    }
    spdlog::info("[AmsErrorBridge] fault while paused: {}", ev->detail);
    presenter_.present(*ev);
    presented_ = true;
    presented_cause_ = ams.fault_cause();
    fault_surface_correlation::record_surfaced(ev->detail);
}

void AmsErrorBridge::on_action_changed(int action) {
    const bool now_error = (action == static_cast<int>(AmsAction::ERROR));
    const bool was_error = (prev_action_ == static_cast<int>(AmsAction::ERROR));
    const bool was_idle = (prev_action_ == static_cast<int>(AmsAction::IDLE));
    prev_action_ = action;
    // A new operation starting closes whatever fault episode came before it. A
    // fault raised from the console (Happy Hare's load failure) never takes the
    // action through ERROR, so without this boundary the same text failing on
    // the next load would stay suppressed as "already answered". The load a
    // recovery tap started is that answer at work, not a new operation.
    if (was_idle && !now_error && action != static_cast<int>(AmsAction::IDLE) &&
        !presenter_.watching_load()) {
        presenter_.forget_handled_fault();
    }
    if (now_error && !was_error) {
        held_past_edge_ = false;
        // Disarm the post-op cooldown an EARLIER operation left running. Nothing
        // else cancels it on a fault, so ~120s after the error it zeroes the
        // extruder and whichever recovery the user taps next runs into a cold
        // nozzle — failing exactly the way the operation that faulted did.
        //
        // Before the early returns below, deliberately: AmsBackendAfc's
        // current_error() answers nullopt whenever AFC itself has not set
        // error_state — the stuck-action latch drives the action to ERROR on
        // its own — so anything placed after that check would not run on the
        // path this cancel exists for.
        PostOpCooldownManager::instance().cancel();

        // A new fault episode opens here. Anything the user dismissed or acted
        // on during an earlier one stops suppressing, so a fault identical to a
        // previously answered one is shown again instead of being swallowed.
        presenter_.begin_fault_episode();

        auto& ams = AmsState::instance();
        ams.refresh_fault_cause();
        auto* backend = ams.get_backend();
        presented_cause_.clear();

        // The fault's cause, else a snapshot of what the backend was doing. AFC's
        // local action timeout preserves it as "<detail> (timed out)", which is
        // the only description of the fault that exists on that path.
        error_detail_ = ams.fault_cause();
        if (error_detail_.empty() && backend) {
            // A fixed phrase is stored as its catalog key; firmware text passes through.
            error_detail_ = lv_tr(backend->get_system_info().operation_detail.c_str());
        }

        // Last-resort fallback, armed on every ERROR edge and armed BEFORE the
        // early returns for the same reason the cooldown cancel is. It only
        // toasts if nothing else surfaced the fault; see
        // surface_unhandled_error(). Deferred by one queue tick so the other
        // observers on this subject (AmsPanel's loading-error dialog) and
        // GcodeErrorRouter get their chance first — observe<int> queues
        // every handler, so at this instant none of them have run yet and an
        // inline check would toast and then get a modal stacked on top.
        // process_pending() swaps the queue out before draining, so this lands
        // in the following tick, after the whole current batch.
        lifetime_.defer("AmsErrorBridge::surface_unhandled_error",
                        [this]() { surface_unhandled_error(); });

        auto ev = ams.standing_fault();
        if (ev) {
            spdlog::debug("[AmsErrorBridge] presenting error: {}", ev->detail);
            presenter_.present(*ev);
            presented_ = true;
            presented_cause_ = ams.fault_cause();
        }
    } else if (!now_error && was_error && presented_) {
        if (shown_fault_still_stands()) {
            spdlog::debug("[AmsErrorBridge] action left ERROR but the fault stands; keeping it");
            held_past_edge_ = true;
            presenter_.note_stood();
        } else {
            spdlog::debug("[AmsErrorBridge] dismissing error modal (action exited ERROR)");
            presenter_.dismiss();
            presented_ = false;
            held_past_edge_ = false;
        }
    }
    evaluate_current_error_with_cause();
}

void AmsErrorBridge::on_detail_changed(const char* /*detail*/) {
    // Only mid-episode: the rising edge is on_action_changed's job, and a detail
    // change outside ERROR is normal operation chatter (Loading/Unloading/etc.).
    // present_ gates the edge-had-no-ErrorEvent case: if the edge produced no
    // modal (AFC's stuck-action latch), surface_unhandled_error() toasted the
    // detail and re-presenting an ErrorEvent that arrived later would stack a
    // modal on top of that toast.
    if (lv_subject_get_int(AmsState::instance().get_ams_action_subject()) !=
            static_cast<int>(AmsAction::ERROR) ||
        !presented_) {
        return;
    }
    auto& ams = AmsState::instance();
    ams.refresh_fault_cause();
    // A held cause is the fault's text whatever the backend's detail says. The
    // cause that first explains a fault the user closed leaves it closed; a
    // different cause from the one shown is a new fault.
    const std::string cause = ams.fault_cause();
    if (!cause.empty() && !presenter_.is_visible() &&
        (presented_cause_.empty() || cause == presented_cause_)) {
        return;
    }
    auto ev = ams.standing_fault();
    if (!ev) {
        // The fault cleared under our feet before the action subject fell; leave
        // the existing modal and let the falling-edge dismiss handle it.
        return;
    }
    spdlog::debug("[AmsErrorBridge] re-consulting error on detail change mid-episode: {}",
                  ev->detail);
    // present() decides whether this is actually new. It suppresses both a fault
    // already on screen and one the user has answered this episode — the latter
    // matters here because a dismiss-only event's single {"OK",""} action closes
    // the modal without any callback, so every subsequent detail change would
    // otherwise pop the identical dialog straight back up.
    presenter_.present(*ev);
    presented_cause_ = cause;
    // presented_ stays true: this is the same ERROR episode, and the falling-edge
    // dismiss in on_action_changed still fires when action exits ERROR.
}

void AmsErrorBridge::surface_unhandled_error() {
    // The fault can clear inside the tick we waited out (a macro recovered it,
    // another client cleared it). Say nothing about an error that is over.
    if (lv_subject_get_int(AmsState::instance().get_ams_action_subject()) !=
        static_cast<int>(AmsAction::ERROR)) {
        return;
    }
    if (fault_already_on_screen()) {
        return;
    }

    // ERROR, not WARNING: the operation the user asked for did not happen and
    // the machine is sitting in a fault state. A warning-coloured toast reads
    // as "heads up" next to the spinner that just stopped.
    const std::string message = error_detail_.empty()
                                    ? std::string(lv_tr("The filament system reported an error"))
                                    : error_detail_;
    spdlog::warn("[AmsErrorBridge] fault surfaced by nothing else; toasting: {}", message);
    // Claim it, so a `!!` for the same fault arriving after us (a backend that
    // raises ERROR ahead of Klipper's broadcast) does not stack a second toast.
    // `message` and not error_detail_: whichever string we are about to put on
    // screen is the one a later `!!` has to match. When it is the generic
    // fallback nothing will ever match it, which is correct — that string names
    // no fault.
    fault_surface_correlation::record_surfaced(message);
    NOTIFY_ERROR_T(lv_tr("Filament System Error"), "{}", message);
}

bool AmsErrorBridge::fault_already_on_screen() const {
    // Our own present() above, and equally the recovery modal GcodeErrorRouter
    // raises for a classified `!!` line — both end up in this one presenter.
    if (presented_ || presenter_.is_visible()) {
        return true;
    }

    // AmsPanel's loading-error dialog. get_existing_ams_panel(), never
    // get_global_ams_panel(): the latter lazily builds the entire AMS UI, and
    // the user never having opened that panel is precisely the case this
    // fallback exists for.
    //
    // Deliberately NOT ModalStack::empty(): any unrelated modal being open
    // (settings, a confirmation) would suppress a genuine fault notification,
    // and the stack carries no way to tell "a dialog about this fault" from
    // "a dialog". The two specific checks above cover every dialog that
    // actually describes an AMS fault.
    const AmsPanel* panel = get_existing_ams_panel();
    if (panel && panel->is_error_modal_visible()) {
        return true;
    }

    // GcodeErrorRouter classified the same `!!` line to a toast, or to the
    // plain non-recovery modal — neither of which touches presenter_, so
    // nothing above sees them and the user gets two notifications for one
    // fault (#1197). The registry is keyed on the fault text precisely so this
    // stays "a toast about THIS fault": ToastManager::is_visible() is blanket,
    // and consulting it would let an unrelated toast silence a real error,
    // which is the same objection that ruled out ModalStack::empty().
    //
    // AFC makes the match exact rather than approximate: it emits `!! <msg>`
    // and queues the byte-identical string into AFC.message, which is where
    // error_detail_ comes from.
    return fault_surface_correlation::was_recently_surfaced(error_detail_);
}

} // namespace helix

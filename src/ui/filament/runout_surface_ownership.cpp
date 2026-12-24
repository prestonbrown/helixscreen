// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "runout_surface_ownership.h"

#include "ui_modal.h"
#include "ui_nav.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "error_event.h"
#include "fault_modal_registry.h"

#include <string>

namespace helix::runout_ownership {

namespace {

struct Recorded {
    std::optional<uint32_t> at;
    /// The presenter's dialog; cleared when LVGL deletes it.
    lv_obj_t* dialog = nullptr;
    /// The fault notification's tracking key for an alert.
    std::string alert_key;
};

Recorded& recorded() {
    static Recorded r;
    return r;
}

void forget_dialog(lv_event_t* e) {
    if (recorded().dialog == lv_event_get_target_obj(e)) {
        recorded().dialog = nullptr;
    }
}

/// A dialog in the modal stack, or a panel open on the navigation stack (covered or not).
bool dialog_on_screen(lv_obj_t* dialog) {
    auto& stack = ModalStack::instance();
    lv_obj_t* backdrop = stack.backdrop_for(dialog);
    return (backdrop && !stack.is_exiting(backdrop)) || helix::nav::is_open(dialog);
}

bool recorded_dialog_visible() {
    const Recorded& r = recorded();
    return (r.dialog && dialog_on_screen(r.dialog)) ||
           (!r.alert_key.empty() && ui::fault_modal_showing(r.alert_key));
}

/// Whether @p tick falls between @p from and @p to, ticks wrapping.
bool tick_within(uint32_t tick, uint32_t from, uint32_t to) {
    return lv_tick_diff(tick, from) <= lv_tick_diff(to, from);
}

/// Whether the backend will swap this runout to another spool on its own.
bool backend_swaps_on_runout(const AmsBackend& backend) {
    if (backend.get_endless_spool_capabilities().enabled != printer::EndlessSpoolEnabled::On) {
        return false;
    }
    const int slot = backend.get_current_slot();
    if (slot < 0) {
        return false;
    }
    const auto backup = backend.runout_backup_for(slot);
    return backup && *backup >= 0;
}

} // namespace

void note_fault_dialog(const ErrorEvent& e, lv_obj_t* dialog) {
    if (!is_filament_system_source(e.source)) {
        return;
    }
    Recorded& r = recorded();
    r.at = lv_tick_get();
    r.alert_key.clear();
    if (dialog != r.dialog) {
        r.dialog = dialog;
        if (dialog) {
            // DECLARATIVE_OK: LV_EVENT_DELETE cleanup has no declarative equivalent.
            lv_obj_add_event_cb(dialog, forget_dialog, LV_EVENT_DELETE, nullptr);
        }
    }
}

void note_fault_alert(const ErrorEvent& e, const char* title) {
    if (!is_filament_system_source(e.source)) {
        return;
    }
    Recorded& r = recorded();
    r.at = lv_tick_get();
    r.dialog = nullptr;
    r.alert_key = ui::fault_dedup_key(title, e.detail.c_str());
}

void clear_for_test() {
    recorded() = Recorded{};
}

Surface decide(const Facts& facts) {
    if (facts.fault_dialog_visible) {
        return Surface::Backend;
    }
    if (facts.last_fault_dialog) {
        // A pause of unknown age has no start to measure from, so a dialog in the
        // last grace window stands for it.
        const bool since_pause =
            facts.paused_at ? tick_within(*facts.last_fault_dialog, *facts.paused_at, facts.now)
                            : lv_tick_diff(facts.now, *facts.last_fault_dialog) <= facts.grace_ms;
        if (since_pause) {
            return Surface::Backend;
        }
    }
    if (facts.backend_resolving) {
        return Surface::AwaitBackend;
    }
    if (facts.paused_at && lv_tick_diff(facts.now, *facts.paused_at) < facts.grace_ms) {
        return Surface::AwaitBackend;
    }
    return Surface::Ours;
}

uint32_t recheck_in_ms(const Facts& facts) {
    const uint32_t elapsed =
        facts.paused_at ? lv_tick_diff(facts.now, *facts.paused_at) : facts.grace_ms;
    return elapsed < facts.grace_ms ? facts.grace_ms - elapsed : kBusyRecheckMs;
}

Facts current_facts(std::optional<uint32_t> paused_at) {
    Facts facts;
    facts.now = lv_tick_get();
    facts.paused_at = paused_at;
    facts.last_fault_dialog = recorded().at;
    facts.fault_dialog_visible = recorded_dialog_visible();
    auto& ams = AmsState::instance();
    const AmsBackend* backend = ams.get_backend();
    facts.grace_ms = 1000U * (backend ? backend->traits().runout_fault_grace_s
                                      : BackendTraits{}.runout_fault_grace_s);
    facts.backend_resolving =
        ams.is_filament_operation_active() || (backend && backend_swaps_on_runout(*backend));
    return facts;
}

} // namespace helix::runout_ownership

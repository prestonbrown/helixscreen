// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "runout_surface_ownership.h"

#include "ams_backend.h"
#include "ams_state.h"

#include <lvgl.h>

namespace helix::runout_ownership {

namespace {

std::optional<uint32_t>& last_fault_dialog() {
    static std::optional<uint32_t> tick;
    return tick;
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

void note_fault_dialog_shown() {
    last_fault_dialog() = lv_tick_get();
}

void clear_for_test() {
    last_fault_dialog().reset();
}

Surface decide(const Facts& facts) {
    if (facts.last_fault_dialog) {
        // A pause of unknown age has no start to measure from, so a dialog in the
        // last grace window stands for it.
        const bool since_pause =
            facts.paused_at
                ? tick_within(*facts.last_fault_dialog, *facts.paused_at, facts.now)
                : lv_tick_diff(facts.now, *facts.last_fault_dialog) <= kBackendFaultGraceMs;
        if (since_pause) {
            return Surface::Backend;
        }
    }
    if (facts.backend_resolving) {
        return Surface::Backend;
    }
    if (facts.paused_at && lv_tick_diff(facts.now, *facts.paused_at) < kBackendFaultGraceMs) {
        return Surface::AwaitBackend;
    }
    return Surface::Ours;
}

uint32_t recheck_in_ms(const Facts& facts) {
    if (!facts.paused_at) {
        return 0;
    }
    const uint32_t elapsed = lv_tick_diff(facts.now, *facts.paused_at);
    return elapsed < kBackendFaultGraceMs ? kBackendFaultGraceMs - elapsed : 0;
}

Facts current_facts(std::optional<uint32_t> paused_at) {
    Facts facts;
    facts.now = lv_tick_get();
    facts.paused_at = paused_at;
    facts.last_fault_dialog = last_fault_dialog();
    auto& ams = AmsState::instance();
    const AmsBackend* backend = ams.get_backend();
    facts.backend_resolving =
        ams.is_filament_operation_active() || (backend && backend_swaps_on_runout(*backend));
    return facts;
}

} // namespace helix::runout_ownership

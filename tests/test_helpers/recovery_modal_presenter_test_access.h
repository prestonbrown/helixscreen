// Copyright (C) 2025-2026 356C LLC
// tests/test_helpers/recovery_modal_presenter_test_access.h
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_nav.h"

#include "recovery_modal_presenter.h"

#include <string>
#include <vector>

// White-box accessor (declared friend in recovery_modal_presenter.h) — avoids
// adding _for_testing() methods to the production class ([L065]/[L088]).
//
// Shared by test_recovery_modal_presenter.cpp and test_ams_error_bridge.cpp so
// the two test files do not each define the friend struct (ODR).
struct RecoveryModalPresenterTestAccess {
    /// The body of the modal's action callback for a gcode action. present()'s
    /// lambda forwards every action without a guided flow here, so calling it
    /// is the button tap.
    static void tap(helix::ui::RecoveryModalPresenter& p, const std::string& gcode) {
        p.on_recovery_tapped(gcode);
    }
    static bool preheating(const helix::ui::RecoveryModalPresenter& p) {
        return p.preheat_timer_ != nullptr;
    }
    /// The user leaving the panel with Back: a close nobody asked the owner for,
    /// which the presenter learns from the panel's dismiss callback and parks.
    static void user_dismiss(helix::ui::RecoveryModalPresenter&) {
        helix::ui::RecoveryFaultOverlay& panel = helix::ui::get_recovery_fault_overlay();
        if (panel.get_root()) {
            helix::nav::close_overlay(panel.get_root());
        }
    }
    /// Whether the fault is parked behind its reopen toast.
    static bool parked(const helix::ui::RecoveryModalPresenter& p) {
        return p.parked_;
    }
    /// The user closing the parked fault's toast with its X.
    static void close_toast(helix::ui::RecoveryModalPresenter& p) {
        helix::ui::RecoveryModalPresenter::parked_toast_closed_cb(&p);
    }
    /// The reopen toast's button.
    static void tap_reopen(helix::ui::RecoveryModalPresenter& p) {
        p.reopen_parked_fault();
    }
    /// The fault the user has already answered, which present() refuses to put
    /// back on screen. Empty when there is none.
    static const std::string& handled_detail(const helix::ui::RecoveryModalPresenter& p) {
        return p.handled_detail_;
    }
    /// Shrink the nozzle-reaches-target budget so the give-up path is reachable
    /// without running 300s of LVGL ticks.
    static void set_preheat_budget_ms(helix::ui::RecoveryModalPresenter& p, uint32_t ms) {
        p.preheat_budget_ms_ = ms;
    }
    /// The action set currently wired to the on-screen modal. present() assigns
    /// this only when it does NOT dedup, so it is the observable that
    /// distinguishes "replaced" from "suppressed".
    static const std::vector<helix::RecoveryAction>&
    active_actions(const helix::ui::RecoveryModalPresenter& p) {
        return p.active_actions_;
    }
    /// The detail string currently shown. present() assigns this only when it
    /// does NOT dedup. Reading it after a re-consult lets the bridge test prove
    /// a mid-ERROR detail change re-presented rather than going stale.
    static const std::string& shown_detail(const helix::ui::RecoveryModalPresenter& p) {
        return p.shown_detail_;
    }
    /// What the Resume offer's button re-checks before it sends.
    static bool resume_still_due(const helix::ui::RecoveryModalPresenter& p, int lane) {
        return p.resume_still_due(lane);
    }
};

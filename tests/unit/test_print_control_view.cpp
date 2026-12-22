// Copyright (C) 2025-2026 356C LLC
// tests/unit/test_print_control_view.cpp
// SPDX-License-Identifier: GPL-3.0-or-later
#include "print_control_view.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::PrintJobState;
using helix::ui::compute_control_button_view;
using helix::ui::ControlButtonInputs;
using helix::ui::PendingAction;
using helix::ui::StopRoute;

TEST_CASE("control view: what each printer and screen state does to the two buttons",
          "[print_control_view][preparing][2054]") {
    using J = PrintJobState;
    using L = PrintState;
    using A = PendingAction;
    constexpr auto kPause = helix::ui::kControlLabelPause;
    constexpr auto kResume = helix::ui::kControlLabelResume;
    constexpr auto kAbort = StopRoute::Abort;
    constexpr auto kRetire = StopRoute::RetirePreparing;
    constexpr auto kCancelSent = StopRoute::CancelSentStart;
    struct Macros {
        bool pause, resume, cancel;
    };
    constexpr Macros kAll{true, true, true};
    constexpr Macros kNoCancel{true, true, false};
    struct Row {
        const char* name;
        J job;
        L lifecycle;
        bool preparing_job;
        A pending;
        Macros macros;
        bool start_sent, cancel_requested, announced;
        const char* label;
        bool primary, stop;
        StopRoute route;
    };
    // Affordance follows PrintState (#798): pre-print work run host-side in front of the
    // job, or inside Klipper's PRINT_START, gives the same buttons. Only where Stop goes
    // differs.
    const Row rows[] = {
        {"printing", J::PRINTING, L::Printing, false, A::None, kAll, false, false, false, kPause,
         true, true, kAbort},
        {"paused", J::PAUSED, L::Paused, false, A::None, kAll, false, false, false, kResume, true,
         true, kAbort},
        {"standby", J::STANDBY, L::Idle, false, A::None, kAll, false, false, false, kPause, false,
         false, kAbort},
        {"complete", J::COMPLETE, L::Idle, false, A::None, kAll, false, false, false, kPause, false,
         false, kAbort},
        {"cancelled", J::CANCELLED, L::Idle, false, A::None, kAll, false, false, false, kPause,
         false, false, kAbort},
        {"error", J::ERROR, L::Idle, false, A::None, kAll, false, false, false, kPause, false,
         false, kAbort},
        {"pause in flight", J::PRINTING, L::Printing, false, A::Pausing, kAll, false, false, false,
         helix::ui::kControlLabelPausing, false, true, kAbort},
        {"resume in flight", J::PAUSED, L::Paused, false, A::Resuming, kAll, false, false, false,
         helix::ui::kControlLabelResuming, false, true, kAbort},
        {"no pause macro",
         J::PRINTING,
         L::Printing,
         false,
         A::None,
         {false, true, true},
         false,
         false,
         false,
         kPause,
         false,
         true,
         kAbort},
        {"no resume macro",
         J::PAUSED,
         L::Paused,
         false,
         A::None,
         {true, false, true},
         false,
         false,
         false,
         kResume,
         false,
         true,
         kAbort},
        {"no cancel macro", J::PRINTING, L::Printing, false, A::None, kNoCancel, false, false,
         false, kPause, true, false, kAbort},
        // Host-side block: print_stats still describes the previous job.
        {"preparing host-side", J::COMPLETE, L::Preparing, true, A::None, kAll, false, false, false,
         kPause, false, true, kRetire},
        {"retiring needs no cancel macro", J::COMPLETE, L::Preparing, true, A::None, kNoCancel,
         false, false, false, kPause, false, true, kRetire},
        // Klipper already says printing, and PAUSE mid-macro would land at the next move.
        {"preparing inside PRINT_START", J::PRINTING, L::Preparing, false, A::None, kAll, false,
         false, false, kPause, false, true, kAbort},
        // Sent but unreported (#1890): withdrawing it locally would stop nothing.
        {"start sent", J::COMPLETE, L::Preparing, true, A::None, kAll, true, false, false, kPause,
         false, true, kCancelSent},
        {"sent start needs no cancel macro", J::COMPLETE, L::Preparing, true, A::None, kNoCancel,
         true, false, false, kPause, false, true, kCancelSent},
        {"sent start, cancel in flight", J::COMPLETE, L::Preparing, true, A::None, kAll, true, true,
         false, kPause, false, false, kCancelSent},
        {"reported, cancel in flight", J::PRINTING, L::Printing, false, A::None, kAll, false, true,
         false, kPause, true, false, kAbort},
        // Another app started it (#2054): only a cancel sent to the printer stops it.
        {"printer-announced start", J::CANCELLED, L::Preparing, false, A::None, kNoCancel, false,
         false, true, kPause, false, true, kCancelSent},
        {"announced, cancel in flight", J::CANCELLED, L::Preparing, false, A::None, kNoCancel,
         false, true, true, kPause, false, false, kCancelSent},
        {"announced start holding its job", J::PRINTING, L::Preparing, false, A::None, kAll, false,
         false, true, kPause, false, true, kAbort},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const ControlButtonInputs in{row.job,           row.lifecycle,    row.preparing_job,
                                     row.pending,       row.macros.pause, row.macros.resume,
                                     row.macros.cancel, row.start_sent,   row.cancel_requested,
                                     row.announced};
        const auto v = compute_control_button_view(in);
        CHECK(std::string(v.primary_label) == row.label);
        const std::string icon = row.pending != A::None ? helix::ui::kControlIconHourglass
                                 : row.job == J::PAUSED ? helix::ui::kControlIconPlay
                                                        : helix::ui::kControlIconPause;
        CHECK(std::string(v.primary_icon) == icon);
        CHECK(v.primary_enabled == row.primary);
        CHECK(v.stop_enabled == row.stop);
        CHECK(v.stop_route == row.route);
    }
}

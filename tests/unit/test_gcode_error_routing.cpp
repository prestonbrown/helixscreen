// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "error_event.h"
#include "gcode_error_router.h"

#include "catch_amalgamated.hpp"

using helix::ErrorEvent;
using helix::ErrorSeverity;
using helix::PresentAs;
using helix::RecoverDispatch;
using helix::RecoveryAction;

TEST_CASE("Error event -> modal, toast or nothing, and what its recover button runs",
          "[error-center][routing][1172]") {
    RecoveryAction hot{"Resume", "RESUME", "a::resume", ""};
    hot.needs_hot_nozzle = true; // a toast has no preheat gate (#1193)
    struct Row {
        const char* name;
        ErrorSeverity severity;
        std::vector<RecoveryAction> actions;
        PresentAs presentation;
        RecoverDispatch dispatch;
    };
    using S = ErrorSeverity;
    using P = PresentAs;
    using D = RecoverDispatch;
    const Row rows[] = {
        {"critical", S::CRITICAL, {}, P::MODAL, D::PLAIN_TOAST},
        {"critical with action",
         S::CRITICAL,
         {{"Reset CFS", "BOX_ERROR_CLEAR", "t"}},
         P::MODAL_WITH_RECOVER,
         D::GCODE},
        {"info", S::INFO, {}, P::NONE, D::PLAIN_TOAST},
        {"warning", S::WARNING, {}, P::TOAST, D::PLAIN_TOAST},
        {"own gcode",
         S::WARNING,
         {{"Re-seat lane", "AFC_RESEAT LANE=lane1", "afc::reseat", ""}},
         P::TOAST_WITH_RECOVER,
         D::GCODE},
        // Identified by its log_tag: an empty gcode alone means "dismiss".
        {"key298",
         S::WARNING,
         {{"Recover", "", "error_classify::key298_recover", ""}},
         P::TOAST_WITH_RECOVER,
         D::RECOVERY_SERVICE},
        // A toast has one button.
        {"two actions",
         S::WARNING,
         {{"Resume", "RESUME", "a::resume", ""}, {"Unload", "TOOL_UNLOAD", "a::unload", ""}},
         P::TOAST_WITH_RECOVER,
         D::ESCALATE_TO_MODAL},
        {"hot nozzle action", S::WARNING, {hot}, P::TOAST_WITH_RECOVER, D::ESCALATE_TO_MODAL},
        // Nothing to run, so a button would do nothing; the fault still shows.
        {"unrunnable action",
         S::WARNING,
         {{"OK", "", "some::dismiss", ""}},
         P::TOAST_WITH_RECOVER,
         D::PLAIN_TOAST},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        ErrorEvent e;
        e.severity = r.severity;
        e.recovery_actions = r.actions;
        CHECK(helix::decide_presentation(e) == r.presentation);
        CHECK(helix::decide_recover_dispatch(e) == r.dispatch);
    }
}

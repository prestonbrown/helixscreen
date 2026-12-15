// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A held toast draws in the severity of the event it presents: a notice the
// user may ignore is a warning toast, only a fault is an error toast.

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/gcode_error_router_test_access.h"
#include "../ui_test_utils.h"
#include "error_event.h"
#include "gcode_error_router.h"
#include "recovery_modal_presenter.h"

#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

struct Surfaced {
    std::vector<helix::ui::NotificationEvent> events;
    Surfaced() {
        helix::ui::set_test_notification_event_hook(
            [this](const helix::ui::NotificationEvent& e) { events.push_back(e); });
    }
    ~Surfaced() {
        helix::ui::set_test_notification_event_hook(nullptr);
    }
};

helix::ErrorEvent event_of(helix::ErrorSeverity severity, const char* title) {
    helix::ErrorEvent e;
    e.severity = severity;
    e.title = title;
    e.detail = "Automatically heating the nozzle";
    return e;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "a WARNING toast is drawn as a warning",
                 "[gcode_error][toast_severity]") {
    helix::ui::RecoveryModalPresenter presenter(nullptr);
    helix::GcodeErrorRouter router(nullptr, nullptr, presenter);
    Surfaced seen;

    for (const char* title : {"", "Happy Hare"}) {
        seen.events.clear();
        GcodeErrorRouterTestAccess::show_deferred(
            router, event_of(helix::ErrorSeverity::WARNING, title), helix::PresentAs::TOAST,
            "Automatically heating the nozzle");
        REQUIRE(seen.events.size() == 1);
        CHECK(seen.events[0].severity == ToastSeverity::WARNING);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "a CRITICAL toast-class event is drawn as an error",
                 "[gcode_error][toast_severity]") {
    helix::ui::RecoveryModalPresenter presenter(nullptr);
    helix::GcodeErrorRouter router(nullptr, nullptr, presenter);
    Surfaced seen;

    GcodeErrorRouterTestAccess::show_deferred(router, event_of(helix::ErrorSeverity::CRITICAL, ""),
                                              helix::PresentAs::TOAST,
                                              "Heater extruder not heating");
    REQUIRE(seen.events.size() == 1);
    CHECK(seen.events[0].severity == ToastSeverity::ERROR);
}

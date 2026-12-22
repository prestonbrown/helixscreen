// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_status.h"

#include "../lvgl_test_fixture.h"

#include "../catch_amalgamated.hpp"

namespace {

class TestableRunoutGuidanceModal : public RunoutGuidanceModal {
  public:
    using RunoutGuidanceModal::on_cancel;
    using RunoutGuidanceModal::on_ok;
    using RunoutGuidanceModal::on_quaternary;
    using RunoutGuidanceModal::on_quinary;
    using RunoutGuidanceModal::on_senary;
    using RunoutGuidanceModal::on_tertiary;
};

} // namespace

// Each button must reach its own callback: one of them cancels the print.
TEST_CASE_METHOD(LVGLTestFixture, "RunoutGuidanceModal: each button runs only its own callback",
                 "[characterization][modals]") {
    TestableRunoutGuidanceModal modal;
    std::string called;
    modal.set_on_load_filament([&]() { called += "load "; });
    modal.set_on_unload_filament([&]() { called += "unload "; });
    modal.set_on_purge([&]() { called += "purge "; });
    modal.set_on_resume([&]() { called += "resume "; });
    modal.set_on_cancel_print([&]() { called += "cancel "; });
    modal.set_on_ok_dismiss([&]() { called += "dismiss "; });

    const std::pair<void (TestableRunoutGuidanceModal::*)(), const char*> buttons[] = {
        {&TestableRunoutGuidanceModal::on_ok, "load "},
        {&TestableRunoutGuidanceModal::on_cancel, "resume "},
        {&TestableRunoutGuidanceModal::on_tertiary, "cancel "},
        {&TestableRunoutGuidanceModal::on_quaternary, "unload "},
        {&TestableRunoutGuidanceModal::on_quinary, "purge "},
        {&TestableRunoutGuidanceModal::on_senary, "dismiss "}};
    for (const auto& [press, expected] : buttons) {
        CAPTURE(expected);
        called.clear();
        (modal.*press)();
        CHECK(called == expected);
    }
}

// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// ui_wizard_create_targeted() runs only the requested steps, for hardware reconfiguration.
// Finishing fires on_complete and clears the subset without setting wizard_completed.

#include "ui_wizard.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::wizard::StepId;

TEST_CASE_METHOD(LVGLUITestFixture, "targeted wizard walks its requested steps and finishes",
                 "[wizard][targeted]") {
    REQUIRE(ui_wizard_active_step_subset().empty());

    const std::vector<StepId> wanted = {StepId::HeaterSelect, StepId::FanSelect, StepId::LedSelect};
    bool completed = false;
    // The first step is navigated to on creation.
    REQUIRE(ui_wizard_create_targeted(test_screen(), wanted, [&]() { completed = true; }) !=
            nullptr);
    REQUIRE(ui_wizard_active_step_subset() == wanted);
    REQUIRE(is_wizard_active());

    auto text = [](const char* name) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        return std::string(lv_subject_get_string(subject));
    };
    auto number = [](const char* name) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    };

    // The subset is the settled total. No cancel callback, so no Back on the first step.
    CHECK(text("wizard_step_text") == "Step 1 of 3");
    CHECK(number("wizard_is_final_step") == 0);
    CHECK(number("wizard_back_visible") == 0);
    CHECK(text("wizard_next_text") == "Next");
    CHECK(text("wizard_skip_text") == "Skip");

    ui_wizard_navigate_to_step(StepId::LedSelect);
    CHECK(text("wizard_step_text") == "Step 3 of 3");
    CHECK(number("wizard_is_final_step") == 1);
    CHECK(text("wizard_next_text") == "Finish");
    CHECK(text("wizard_skip_text") == "Skip for now");

    REQUIRE_FALSE(completed);
    ui_wizard_complete_targeted();
    REQUIRE(completed);
    REQUIRE(ui_wizard_active_step_subset().empty());
    REQUIRE_FALSE(is_wizard_active());
}

// Full-flow (no subset) navigation: the "of N" pair must hide through the
// connection step - where the denominator is still an estimate - and appear
// once the wizard is past it. The lurch this prevents: detection applies a
// preset between steps, and "Step 2 of 6" -> "Step 3 of 3" reads as the wizard
// skipping something (or "1 of 7" -> "2 of 11" growing) while both were honest
// recomputations.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "full-flow wizard hides the step total until the connection settles it",
                 "[1550][wizard]") {
    ui_wizard_init_subjects();

    lv_subject_t* step_text = lv_xml_get_subject(nullptr, "wizard_step_text");
    REQUIRE(step_text != nullptr);
    auto shows_total = [step_text]() {
        return std::string(lv_subject_get_string(step_text)).find(" of ") != std::string::npos;
    };

    // "The connection settles it" means Klipper actually reported hardware —
    // wizard_total_is_settled() requires that signal past Connection, not just
    // position. Seed a heater so PrinterIdentify sees a printer discovery
    // actually completed.
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPIMock api{client, state};
    helix::writable_hardware(api).parse_objects(nlohmann::json::array({"extruder", "heater_bed"}));
    set_moonraker_api(&api);
    // RAII rather than a trailing reset: a failed REQUIRE below would throw and
    // skip it, leaving this process-global pointed at a stack object other
    // wizard tests in the shard then dereference.
    struct ApiGuard {
        ~ApiGuard() {
            set_moonraker_api(nullptr);
        }
    } api_guard;

    // Language and Wifi sit before Connection: total hidden.
    ui_wizard_navigate_to_step(StepId::Language);
    REQUIRE_FALSE(shows_total());
    ui_wizard_navigate_to_step(StepId::Wifi);
    REQUIRE_FALSE(shows_total());

    // Past the connection the printer is discovered and the denominator holds.
    ui_wizard_navigate_to_step(StepId::PrinterIdentify);
    REQUIRE(shows_total());

    // No deinit: other wizard tests in this shard reuse these process-wide
    // subjects, and init_subjects() is idempotent for the next one.
}

namespace {

/// The text of the first label under @p obj, or empty.
std::string first_label_text(lv_obj_t* obj) {
    if (lv_obj_check_type(obj, &lv_label_class)) {
        return lv_label_get_text(obj);
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        const std::string text = first_label_text(lv_obj_get_child(obj, static_cast<int32_t>(i)));
        if (!text.empty()) {
            return text;
        }
    }
    return {};
}

} // namespace

// The wizard's footer is the calibration frame's: Back, Skip and the primary
// (Next / Finish), each driven by the wizard's subjects.
TEST_CASE_METHOD(LVGLUITestFixture, "setup wizard footer follows the step's subjects",
                 "[wizard][wizard_frame]") {
    lv_obj_t* root = ui_wizard_create_targeted(test_screen(),
                                               {StepId::HeaterSelect, StepId::FanSelect}, []() {});
    REQUIRE(root != nullptr);

    lv_obj_t* back = lv_obj_find_by_name(root, "btn_back");
    lv_obj_t* skip = lv_obj_find_by_name(root, "btn_skip");
    lv_obj_t* next = lv_obj_find_by_name(root, "btn_next");
    REQUIRE(back != nullptr);
    REQUIRE(skip != nullptr);
    REQUIRE(next != nullptr);
    lv_subject_t* passed = lv_xml_get_subject(nullptr, "connection_test_passed");
    lv_subject_t* show_skip = lv_xml_get_subject(nullptr, "wizard_show_skip");
    lv_subject_t* nav = lv_xml_get_subject(nullptr, "nav_buttons_enabled");
    REQUIRE(passed != nullptr);
    REQUIRE(show_skip != nullptr);
    REQUIRE(nav != nullptr);

    // First step, no cancel callback: no Back; Next, not Skip.
    lv_subject_set_int(passed, 1);
    lv_subject_set_int(show_skip, 0);
    process_lvgl(10);
    CHECK(lv_obj_is_hidden(back));
    CHECK(lv_obj_is_hidden(skip));
    CHECK_FALSE(lv_obj_is_hidden(next));
    CHECK(first_label_text(next) == "Next");
    CHECK_FALSE(lv_obj_has_state(next, LV_STATE_DISABLED));

    // The step's verdict gates Next.
    lv_subject_set_int(passed, 0);
    process_lvgl(10);
    CHECK(lv_obj_has_state(next, LV_STATE_DISABLED));
    lv_subject_set_int(passed, 1);

    // The wizard runs before Moonraker is up: an unreachable printer does not.
    const int nav_was = lv_subject_get_int(nav);
    lv_subject_set_int(nav, 0);
    process_lvgl(10);
    CHECK_FALSE(lv_obj_has_state(next, LV_STATE_DISABLED));
    lv_subject_set_int(nav, nav_was);

    // A step offering its own action shows Skip in Next's place.
    lv_subject_set_int(show_skip, 1);
    process_lvgl(10);
    CHECK(lv_obj_is_hidden(next));
    CHECK_FALSE(lv_obj_is_hidden(skip));
    CHECK(first_label_text(skip) == "Skip");
    lv_subject_set_int(show_skip, 0);

    // Last step: Back, and Finish / Skip for now.
    ui_wizard_navigate_to_step(StepId::FanSelect);
    lv_subject_set_int(passed, 1);
    process_lvgl(10);
    CHECK_FALSE(lv_obj_is_hidden(back));
    CHECK(first_label_text(back) == "Back");
    CHECK(first_label_text(next) == "Finish");
    lv_subject_set_int(show_skip, 1);
    process_lvgl(10);
    CHECK(first_label_text(skip) == "Skip for now");
    lv_subject_set_int(show_skip, 0);

    ui_wizard_complete_targeted();
}

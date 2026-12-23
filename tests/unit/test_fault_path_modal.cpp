// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_fault_path_modal.cpp
 * @brief The AFC position graphic reaches the modals (#1184).
 *
 * RecoveryFaultModal (the `!!` path) and AmsLoadingErrorModal hand their text through
 * helix::ui::fault_path_apply(), which publishes the stop point to `fault_path_segment`;
 * ActionPromptModal publishes from its own text. `<fault_path/>` hides itself on 0, so an
 * unrecognised message renders as it would with no diagram.
 */

#include "ui_ams_loading_error_modal.h"
#include "ui_fault_path.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/label_fits.h"
#include "action_prompt_modal.h"
#include "ams_types.h"
#include "core/static_subject_registry.h"
#include "error_event.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "recovery_modal_presenter.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

/// AFC.py:1345, exactly as it arrives — lane prefix, sentence, art, labels.
const std::string kPreGearFault =
    "lane1 filament failed to trigger pre extruder gear toolhead sensor, CHECK FILAMENT PATH\n"
    "||=====||====||==>--||\n"
    "TRG   LOAD   HUB   TOOL";

const std::string kPreGearSentence =
    "lane1 filament failed to trigger pre extruder gear toolhead sensor, CHECK FILAMENT PATH";

/// Not one of AFC's five diagram-bearing faults.
const std::string kUnknownFault = "!! Move out of range: 300.000 0.000 10.000 [0.000]";

int fault_segment() {
    lv_subject_t* s = lv_xml_get_subject(nullptr, "fault_path_segment");
    REQUIRE(s != nullptr);
    return lv_subject_get_int(s);
}

/// The graphic is present in the tree but hides itself; "shown" means both.
bool graphic_visible(lv_obj_t* root) {
    lv_obj_t* g = lv_obj_find_by_name(root, "fault_path");
    return g != nullptr && !lv_obj_is_hidden(g);
}

/// Every caption in fault_path.xml, so "exactly one is visible" is checkable.
const char* const kAllCaptions[] = {
    "fault_path_stop_caption_spool",
    "fault_path_stop_caption_hub",
    "fault_path_stop_caption_output",
    "fault_path_stop_caption_toolhead",
};

int visible_captions(lv_obj_t* root) {
    int visible = 0;
    for (const char* name : kAllCaptions) {
        lv_obj_t* caption = lv_obj_find_by_name(root, name);
        REQUIRE(caption != nullptr);
        visible += lv_obj_is_hidden(caption) ? 0 : 1;
    }
    return visible;
}

helix::ErrorEvent make_event(const std::string& detail) {
    helix::ErrorEvent e;
    e.source = helix::ErrorSource::AFC;
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.title = "Filament System Error";
    e.detail = detail;
    e.recovery_actions = {
        {"Resume", "RESUME", "afc::resume", "primary", /*needs_hot_nozzle=*/true},
    };
    return e;
}

/// The fault dialog's message text.
std::string fault_body_text(lv_obj_t* screen) {
    lv_obj_t* message = lv_obj_find_by_name(screen, "dialog_message");
    REQUIRE(message != nullptr);
    return lv_label_get_text(message);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "the fault position is named in words, not only in color",
                 "[afc][fault][modal][1196]") {
    auto* graphic =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "fault_path", nullptr));
    REQUIRE(graphic != nullptr);

    struct Row {
        const char* message;
        helix::PathSegment segment;
        const char* caption;
    };
    // One per AFC fault position, message text as afc_fault_position() sees it.
    const Row rows[] = {
        {"lane1 FAILED TO LOAD, CHECK FILAMENT AT TRIGGER", helix::PathSegment::SPOOL,
         "fault_path_stop_caption_spool"},
        {"lane1 filament did not trigger hub sensor, CHECK FILAMENT PATH", helix::PathSegment::HUB,
         "fault_path_stop_caption_hub"},
        {"lane1 filament failed to trigger pre extruder gear toolhead sensor, CHECK FILAMENT PATH",
         helix::PathSegment::OUTPUT, "fault_path_stop_caption_output"},
        {"lane1 filament failed to trigger post extruder gear toolhead sensor, CHECK FILAMENT PATH",
         helix::PathSegment::TOOLHEAD, "fault_path_stop_caption_toolhead"},
    };

    for (const auto& row : rows) {
        INFO(row.message);
        helix::ui::fault_path_apply(row.message);
        process_lvgl(10);
        REQUIRE(fault_segment() == static_cast<int>(row.segment));
        REQUIRE_FALSE(lv_obj_is_hidden(graphic));
        // Exactly one caption: two would contradict each other, none leaves color alone.
        CHECK(visible_captions(graphic) == 1);
        CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(graphic, row.caption)));
    }

    // Unrecognised message: the component hides, so no caption speaks for it.
    helix::ui::fault_path_apply(kUnknownFault);
    process_lvgl(10);
    CHECK(lv_obj_is_hidden(graphic));

    lv_obj_delete(graphic);
    process_lvgl(10);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "the recovery modal shows the graphic only for a recognised AFC fault",
                 "[afc][fault][modal]") {
    helix::ui::RecoveryModalPresenter presenter(api());

    presenter.present(make_event(kPreGearFault));
    process_lvgl(20);
    REQUIRE(presenter.is_visible());
    lv_obj_t* screen = lv_screen_active();
    CHECK(graphic_visible(screen));
    CHECK(fault_segment() == static_cast<int>(helix::PathSegment::OUTPUT));
    // The art rows are gone; the sentence survives.
    CHECK(fault_body_text(screen) == kPreGearSentence);
    presenter.dismiss();
    process_lvgl(20);

    presenter.present(make_event(kUnknownFault));
    process_lvgl(20);
    REQUIRE(presenter.is_visible());
    screen = lv_screen_active();
    CHECK_FALSE(graphic_visible(screen));
    CHECK(fault_body_text(screen) == kUnknownFault);
    presenter.dismiss();
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture, "the loading-error modals carry their own message and graphic",
                 "[afc][fault][modal]") {
    lv_xml_register_component_from_file("A:ui_xml/ams_loading_error_modal.xml");
    // AmsPanel and the standing-fault dialog each keep one alive all session.
    helix::ui::AmsLoadingErrorModal panel_modal;
    helix::ui::AmsLoadingErrorModal fault_modal;
    auto text_of = [](helix::ui::AmsLoadingErrorModal& m, const char* name) {
        return std::string(lv_label_get_text(lv_obj_find_by_name(m.dialog(), name)));
    };

    // AmsPanel::show_loading_error_modal() runs operation_detail through fault_path_apply().
    // Each pass: which modal, the raw message, the text shown, and whether the diagram shows.
    struct Row {
        helix::ui::AmsLoadingErrorModal* modal;
        std::string raw, shown;
        bool graphic;
    };
    const Row rows[] = {
        {&fault_modal, kPreGearFault, kPreGearSentence, true},
        {&panel_modal, kUnknownFault, kUnknownFault, false},
        {&fault_modal, "fault two", "fault two", false},
    };
    for (const auto& row : rows) {
        INFO(row.raw);
        const std::string shown = helix::ui::fault_path_apply(row.raw);
        CHECK(shown == row.shown);
        REQUIRE(row.modal->show(lv_screen_active(), shown, []() {}));
        process_lvgl(20);
        CHECK(graphic_visible(row.modal->dialog()) == row.graphic);
        CHECK(text_of(*row.modal, "error_message") == shown);
        if (row.graphic) {
            helix::test::require_label_fits(lv_obj_find_by_name(row.modal->dialog(), "error_hint"),
                                            "fault path error hint");
        }
        row.modal->hide();
        process_lvgl(20);
    }
}

namespace {

helix::PromptData make_prompt(const std::string& text) {
    helix::PromptData data;
    data.title = "AFC Calibration";
    data.text_lines = {text};
    data.buttons = {{"Turtle_1", "UNIT_CALIBRATION UNIT=Turtle_1", "primary", "", false, -1}};
    return data;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "the diagram still binds after a printer switch",
                 "[afc][fault][modal][action_prompt]") {
    // The subject backs a component registered once at boot, and a printer switch
    // never re-runs component registration.
    REQUIRE(StaticSubjectRegistry::instance().deinit_one(
        "FaultPath", StaticSubjectRegistry::Scope::PrinterSwitch));
    REQUIRE(lv_xml_get_subject(nullptr, "fault_path_segment") != nullptr);

    helix::ui::RecoveryModalPresenter presenter(api());
    presenter.present(make_event(kPreGearFault));
    process_lvgl(20);
    REQUIRE(graphic_visible(lv_screen_active()));
    presenter.dismiss();
    process_lvgl(20);

    // AFC_CALIBRATION's picker arrives as a plain action:prompt.
    helix::ui::ActionPromptModal prompt;
    REQUIRE(prompt.show_prompt(lv_screen_active(), make_prompt("Select a unit to calibrate.")));
    process_lvgl(20);
    // Unbound, the diagram would show with every caption at once.
    CHECK_FALSE(graphic_visible(prompt.dialog()));
    prompt.hide();
    process_lvgl(20);

    REQUIRE(prompt.show_prompt(lv_screen_active(), make_prompt(kPreGearSentence)));
    process_lvgl(20);
    CHECK(graphic_visible(prompt.dialog()));
    CHECK(visible_captions(prompt.dialog()) == 1);
    CHECK(fault_segment() == static_cast<int>(helix::PathSegment::OUTPUT));
    prompt.hide();
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a prompt over the loading-error modal leaves its diagram up when it closes",
                 "[afc][fault][modal][action_prompt]") {
    lv_xml_register_component_from_file("A:ui_xml/ams_loading_error_modal.xml");
    helix::ui::AmsLoadingErrorModal error_modal;
    REQUIRE(
        error_modal.show(lv_screen_active(), helix::ui::fault_path_apply(kPreGearFault), []() {}));
    process_lvgl(20);
    REQUIRE(graphic_visible(error_modal.dialog()));

    helix::ui::ActionPromptModal prompt;
    REQUIRE(prompt.show_prompt(lv_screen_active(), make_prompt("Select a unit to calibrate.")));
    process_lvgl(20);
    CHECK_FALSE(graphic_visible(prompt.dialog()));
    prompt.hide();
    process_lvgl(20);

    CHECK(fault_segment() == static_cast<int>(helix::PathSegment::OUTPUT));
    CHECK(graphic_visible(error_modal.dialog()));
    error_modal.hide();
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a prompt closing does not overwrite a fault published while it was open",
                 "[afc][fault][modal][action_prompt]") {
    helix::ui::fault_path_publish(kUnknownFault);
    helix::ui::ActionPromptModal prompt;
    REQUIRE(prompt.show_prompt(lv_screen_active(), make_prompt("Select a unit to calibrate.")));
    process_lvgl(20);

    // A later modal publishes its own fault over the open prompt.
    helix::ui::fault_path_publish(kPreGearFault);
    prompt.hide();
    process_lvgl(20);
    CHECK(fault_segment() == static_cast<int>(helix::PathSegment::OUTPUT));
}

// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_filament_mapping_modal_cancel.cpp
 * @brief The picker's auto-color toggle writes straight through to SettingsManager, so every
 *        close but OK restores the stored value.
 */

#include "ui_filament_mapping_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/filament_mapping_modal_test_access.h"
#include "core/update_queue.h"
#include "settings_manager.h"

#include "../catch_amalgamated.hpp"

using helix::ui::FilamentMappingModal;

namespace {

/// LVGLUITestFixture: the modal needs every XML component registered. Restores the
/// persisted preference, which is process-wide.
struct MappingCancelFixture : public LVGLUITestFixture {
    MappingCancelFixture() {
        // Without this set_auto_color_map() silently does not stick.
        helix::SettingsManager::instance().init_subjects();
        prev_ = helix::SettingsManager::instance().get_auto_color_map();
    }

    ~MappingCancelFixture() override {
        helix::SettingsManager::instance().set_auto_color_map(prev_);
        helix::ui::UpdateQueue::instance().drain();
    }

    static bool persisted() {
        return helix::SettingsManager::instance().get_auto_color_map();
    }

    static void set_persisted(bool on) {
        helix::SettingsManager::instance().set_auto_color_map(on);
        REQUIRE(helix::SettingsManager::instance().get_auto_color_map() == on);
    }

    /// A two-tool print against two loaded lanes.
    static void seed(FilamentMappingModal& modal) {
        modal.set_tool_info({{0, 0xE72F1D, "PLA"}, {1, 0x080A0D, "PLA"}});
        modal.set_available_slots(
            {{0, 0, 0x080A0D, "PLA", false, -1}, {1, 0, 0xE72F1D, "PLA", false, -1}});
        modal.set_mappings({});
    }

    bool prev_ = false;
};

} // namespace

TEST_CASE_METHOD(MappingCancelFixture,
                 "OK keeps the toggled auto-color preference; every other "
                 "close restores the stored one",
                 "[filament_mapping][modal][cancel][dismiss]") {
    enum class Close { Ok, Cancel, Backdrop, Hide };
    struct Row {
        const char* name;
        bool stored;
        bool toggled;
        Close close;
        bool after;
    };
    const Row row = GENERATE(values<Row>({
        {"cancel, on", true, true, Close::Cancel, true},
        {"cancel, off", false, true, Close::Cancel, false},
        {"cancel, untouched", true, false, Close::Cancel, true},
        {"OK", true, true, Close::Ok, false},
        {"backdrop tap", true, true, Close::Backdrop, true},
        {"programmatic hide", true, true, Close::Hide, true},
    }));
    CAPTURE(row.name);
    set_persisted(row.stored);

    FilamentMappingModal modal;
    seed(modal);
    REQUIRE(modal.show(test_screen()));
    if (row.toggled) {
        FilamentMappingModalTestAccess::toggle(modal, !row.stored);
        // The toggle writes through, so the revert below has something to undo.
        REQUIRE(persisted() == !row.stored);
    }

    switch (row.close) {
    case Close::Ok:
        FilamentMappingModalTestAccess::ok(modal);
        break;
    case Close::Cancel:
        FilamentMappingModalTestAccess::cancel(modal);
        break;
    case Close::Backdrop:
        lv_obj_send_event(modal.backdrop(), LV_EVENT_CLICKED, nullptr);
        break;
    case Close::Hide:
        modal.hide();
        break;
    }
    helix::ui::UpdateQueue::instance().drain();

    CHECK_FALSE(modal.is_visible());
    CHECK(persisted() == row.after);
}

TEST_CASE_METHOD(MappingCancelFixture,
                 "The start macro note shows only while the picks move a tool",
                 "[filament_mapping][modal][note]") {
    auto find = [](FilamentMappingModal& modal, const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(modal.dialog(), name);
        REQUIRE(obj != nullptr);
        return obj;
    };
    auto identity = [](FilamentMappingModal& modal) {
        helix::ToolMapping t0;
        t0.tool_index = 0;
        t0.mapped_slot = 0;
        t0.mapped_backend = 0;
        helix::ToolMapping t1 = t0;
        t1.tool_index = 1;
        t1.mapped_slot = 1;
        modal.set_mappings({t0, t1});
    };
    auto note_hidden = [&](FilamentMappingModal& modal) {
        return lv_obj_is_hidden(find(modal, "start_macro_note_row"));
    };

    {
        FilamentMappingModal modal;
        seed(modal);
        identity(modal);
        modal.set_start_macro_note("Your PRINT_START line passes EXTRUDER1_TEMP");
        REQUIRE(modal.show(test_screen()));
        CHECK(std::string(lv_label_get_text(find(modal, "start_macro_note"))) ==
              "Your PRINT_START line passes EXTRUDER1_TEMP");
        // Identity picks rewrite nothing, so nothing is left behind.
        CHECK(note_hidden(modal));

        // Tool 0 moved onto slot 1: the rewrite now changes a tool number.
        FilamentMappingModalTestAccess::select_slot(modal, 0, {1, 0, false});
        CHECK_FALSE(note_hidden(modal));

        // Back to its own slot.
        FilamentMappingModalTestAccess::select_slot(modal, 0, {0, 0, false});
        CHECK(note_hidden(modal));

        FilamentMappingModalTestAccess::select_slot(modal, 0, {1, 0, false});
        REQUIRE_FALSE(note_hidden(modal));
        FilamentMappingModalTestAccess::cancel(modal);
        helix::ui::UpdateQueue::instance().drain();

        // Cancel restored identity picks, so a reopen starts hidden.
        REQUIRE(modal.show(test_screen()));
        CHECK(note_hidden(modal));
        FilamentMappingModalTestAccess::cancel(modal);
        helix::ui::UpdateQueue::instance().drain();
    }

    // A second caller that never sets a note must not inherit the first one's,
    // even with a move: the subjects behind the label are shared by every instance.
    FilamentMappingModal other;
    seed(other);
    identity(other);
    REQUIRE(other.show(test_screen()));
    FilamentMappingModalTestAccess::select_slot(other, 0, {1, 0, false});
    CHECK(note_hidden(other));
    FilamentMappingModalTestAccess::cancel(other);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(MappingCancelFixture, "A remap row shows its tool, pick and warning",
                 "[filament_mapping][modal][rows]") {
    set_persisted(false);
    FilamentMappingModal modal;
    modal.set_tool_info({{0, 0xE72F1D, "PLA"}, {1, 0x080A0D, ""}});
    modal.set_available_slots({{0, 0, 0x080A0D, "PLA", false, -1}, {1, 0, 0, "", true, -1}});
    helix::ToolMapping t0;
    t0.tool_index = 0;
    t0.mapped_slot = 0;
    t0.mapped_backend = 0;
    helix::ToolMapping t1 = t0;
    t1.tool_index = 1;
    t1.mapped_slot = 1;
    modal.set_mappings({t0, t1});
    REQUIRE(modal.show(test_screen()));

    lv_obj_t* list = lv_obj_find_by_name(modal.dialog(), "mapping_tool_rows");
    REQUIRE(list != nullptr);
    REQUIRE(lv_obj_get_child_count(list) == 2); // one per tool
    auto part = [&](int tool, const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(lv_obj_get_child(list, tool), name);
        REQUIRE(obj != nullptr);
        return obj;
    };
    auto shown = [&](int tool, const char* name) { return !lv_obj_is_hidden(part(tool, name)); };
    auto text = [&](int tool, const char* name) {
        return std::string(lv_label_get_text(part(tool, name)));
    };

    CHECK(text(0, "tool_label") == "T0");
    CHECK(text(0, "material_label") == "PLA");
    CHECK(shown(0, "material_label"));
    CHECK_FALSE(shown(1, "material_label"));
    CHECK(shown(0, "chosen_swatch"));
    CHECK_FALSE(shown(0, "chosen_swatch_empty"));
    CHECK_FALSE(shown(0, "trigger_warn"));
    // Mapped onto an empty slot: a warning ring and the warning glyph.
    CHECK_FALSE(shown(1, "chosen_swatch"));
    CHECK(shown(1, "chosen_swatch_empty"));
    CHECK(shown(1, "trigger_warn"));
    CHECK(shown(0, "trigger_chevron"));

    // A tap opens the slot picker on the screen.
    const uint32_t before = lv_obj_get_child_count(lv_screen_active());
    lv_obj_send_event(lv_obj_get_child(list, 0), LV_EVENT_CLICKED, nullptr);
    CHECK(lv_obj_get_child_count(lv_screen_active()) > before);

    // Auto-color mode, through the toggle row's switch: the rows dim, lose
    // the chevron and stop taking taps.
    lv_obj_t* toggle =
        lv_obj_find_by_name(lv_obj_find_by_name(modal.dialog(), "auto_color_map_row"), "toggle");
    REQUIRE(toggle != nullptr);
    REQUIRE_FALSE(lv_obj_has_state(toggle, LV_STATE_CHECKED));
    lv_obj_add_state(toggle, LV_STATE_CHECKED);
    lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK_FALSE(shown(0, "trigger_chevron"));
    CHECK_FALSE(lv_obj_is_clickable(lv_obj_get_child(list, 0)));
    // The rows rebuilt in auto-color mode; the toggle row stays, still on.
    CHECK(lv_obj_has_state(toggle, LV_STATE_CHECKED));
    lv_obj_send_event(lv_obj_find_by_name(modal.dialog(), "btn_secondary"), LV_EVENT_CLICKED,
                      nullptr);
    helix::ui::UpdateQueue::instance().drain();
}

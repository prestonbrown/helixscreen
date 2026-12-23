// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// filament_slot_picker.xml bound to the filament_picker_* subjects: its rows, their order and
// reasons, and what each tap answers.

#include "ui_filament_slot_picker.h"
#include "ui_swatch.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/update_queue.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AvailableSlot;
using helix::ui::FilamentSlotPicker;

namespace {

struct SlotPickerFixture : public LVGLUITestFixture {
    SlotPickerFixture() {
        trigger = lv_obj_create(lv_screen_active());
        lv_obj_set_size(trigger, 100, 40);
        lv_obj_set_pos(trigger, 10, 10);
    }
    ~SlotPickerFixture() override {
        picker.hide();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(10);
    }

    static std::vector<AvailableSlot> slots(int n) {
        std::vector<AvailableSlot> out;
        for (int i = 0; i < n; ++i) {
            AvailableSlot s{i, 0, 0xFF0000u + static_cast<uint32_t>(i), "PLA", false, -1};
            s.local_slot_index = i;
            out.push_back(s);
        }
        return out;
    }

    void show(const std::vector<AvailableSlot>& s, const FilamentSlotPicker::Options& options,
              FilamentSlotPicker::Selection current = {}) {
        picker.show(
            lv_screen_active(), trigger, s, current,
            [this](const FilamentSlotPicker::Selection& sel) { chosen = sel; }, options);
    }

    static lv_obj_t* find(const std::string& name) {
        return lv_obj_find_by_name(lv_screen_active(), name.c_str());
    }

    static std::string text_of(lv_obj_t* parent, const char* name) {
        lv_obj_t* label = lv_obj_find_by_name(parent, name);
        REQUIRE(label != nullptr);
        return lv_label_get_text(label);
    }

    static bool hidden(lv_obj_t* obj) {
        return lv_obj_is_hidden(obj);
    }

    static void tap(lv_obj_t* obj) {
        REQUIRE(obj != nullptr);
        lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
    }

    lv_obj_t* trigger = nullptr;
    FilamentSlotPicker picker;
    std::optional<FilamentSlotPicker::Selection> chosen;
};

} // namespace

TEST_CASE_METHOD(SlotPickerFixture,
                 "The slot picker lists the given order with reasons; a tap answers its row",
                 "[slot_picker]") {
    FilamentSlotPicker::Options options;
    options.order = {2, 0, 1};
    options.reasons = {"exact match", "color differs", "empty"};
    show(slots(3), options);
    REQUIRE(picker.is_visible());

    const char* const labels[] = {"Slot 3", "Slot 1", "Slot 2"};
    for (int k = 0; k < 3; ++k) {
        lv_obj_t* row = find("filament_picker_row_" + std::to_string(k));
        REQUIRE(row != nullptr);
        CHECK(text_of(row, "slot_label") == labels[k]);
        CHECK(text_of(row, "slot_material") == "PLA");
        CHECK(text_of(row, "slot_reason") == options.reasons[static_cast<std::size_t>(k)]);
    }
    CHECK(find("filament_picker_row_3") == nullptr);
    CHECK(hidden(find("auto_choice")));
    CHECK(hidden(find("extra_choice")));
    CHECK(hidden(find("cancel_choice")));

    tap(find("filament_picker_row_0"));
    REQUIRE(chosen.has_value());
    CHECK(chosen->slot_index == 2);
    CHECK(chosen->backend_index == 0);
    CHECK_FALSE(chosen->is_auto);
    CHECK_FALSE(chosen->is_extra);
    CHECK_FALSE(picker.is_visible());
}

TEST_CASE_METHOD(SlotPickerFixture, "A row shows an empty, a remembered or a translucent spool",
                 "[slot_picker][translucent]") {
    std::vector<AvailableSlot> s = slots(3);
    s[0].translucent = true;
    s[1].is_empty = true;
    s[1].material.clear();
    s[2].is_empty = true;
    s[2].ghost = true;
    s[2].material = "ASA";
    show(s, {});
    lv_obj_t* empty = find("filament_picker_row_1");
    lv_obj_t* ghost = find("filament_picker_row_2");
    REQUIRE(empty != nullptr);
    REQUIRE(ghost != nullptr);
    CHECK(text_of(empty, "slot_material") == "Empty");
    CHECK(hidden(lv_obj_find_by_name(empty, "swatch")));
    CHECK_FALSE(hidden(lv_obj_find_by_name(empty, "empty_ring")));
    CHECK(hidden(lv_obj_find_by_name(empty, "slot_reason")));
    CHECK(text_of(ghost, "slot_material") == "ASA");
    CHECK_FALSE(hidden(lv_obj_find_by_name(ghost, "swatch")));
    CHECK(hidden(lv_obj_find_by_name(ghost, "empty_ring")));

    lv_obj_t* clear = lv_obj_find_by_name(find("filament_picker_row_0"), "color_swatch_disc");
    lv_obj_t* opaque = lv_obj_find_by_name(ghost, "color_swatch_disc");
    REQUIRE(clear != nullptr);
    REQUIRE(opaque != nullptr);
    CHECK(helix::ui::swatch_paint_translucent(clear));
    CHECK_FALSE(helix::ui::swatch_paint_translucent(opaque));
}

TEST_CASE_METHOD(SlotPickerFixture, "The current answer is marked; Auto answers is_auto",
                 "[slot_picker]") {
    const auto selected = [](const char* name) {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
    };
    FilamentSlotPicker::Options options;
    options.offer_auto = true;
    show(slots(2), options, FilamentSlotPicker::Selection{1, 0, false});
    CHECK(selected("filament_picker_row_1_selected") == 1);
    CHECK(selected("filament_picker_row_0_selected") == 0);
    CHECK(selected("filament_picker_auto_selected") == 0);
    picker.hide();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(10);

    show(slots(2), options, FilamentSlotPicker::Selection{-1, -1, true});
    lv_obj_t* auto_row = find("auto_choice");
    REQUIRE(auto_row != nullptr);
    CHECK_FALSE(hidden(auto_row));
    CHECK(text_of(auto_row, "slot_label") == "Auto");
    CHECK(selected("filament_picker_auto_selected") == 1);

    tap(auto_row);
    REQUIRE(chosen.has_value());
    CHECK(chosen->is_auto);
    CHECK_FALSE(chosen->is_extra);
}

TEST_CASE_METHOD(SlotPickerFixture, "The extra row answers is_extra and Cancel answers nothing",
                 "[slot_picker]") {
    FilamentSlotPicker::Options options;
    options.extra_choice = "More options";
    options.cancel_choice = "Cancel";
    show(slots(2), options);

    SECTION("extra") {
        lv_obj_t* extra = find("extra_choice");
        REQUIRE(extra != nullptr);
        CHECK_FALSE(hidden(extra));
        CHECK(text_of(extra, "slot_label") == "More options");
        tap(extra);
        REQUIRE(chosen.has_value());
        CHECK(chosen->is_extra);
        CHECK(chosen->slot_index == -1);
    }
    SECTION("cancel") {
        tap(find("cancel_choice"));
        CHECK_FALSE(chosen.has_value());
        CHECK_FALSE(picker.is_visible());
    }
}

TEST_CASE_METHOD(SlotPickerFixture,
                 "More slots than the row cap writes no subject past it, and the card scrolls",
                 "[slot_picker]") {
    constexpr int kSlots = static_cast<int>(FilamentSlotPicker::kMaxPickerRows) + 8;
    show(slots(kSlots), {});

    const auto last = std::to_string(FilamentSlotPicker::kMaxPickerRows - 1);
    const auto past = std::to_string(FilamentSlotPicker::kMaxPickerRows);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "filament_picker_row_count")) ==
          static_cast<int>(FilamentSlotPicker::kMaxPickerRows));
    CHECK(find("filament_picker_row_" + last) != nullptr);
    CHECK(find("filament_picker_row_" + past) == nullptr);
    CHECK(lv_xml_get_subject(nullptr, ("filament_picker_row_" + past + "_label").c_str()) ==
          nullptr);

    lv_obj_t* card = find("filament_picker_card");
    REQUIRE(card != nullptr);
    lv_obj_update_layout(card);
    CHECK(lv_obj_get_scroll_bottom(card) > 0);

    // The last listed row answers the last listed slot.
    tap(find("filament_picker_row_" + last));
    REQUIRE(chosen.has_value());
    CHECK(chosen->slot_index == static_cast<int>(FilamentSlotPicker::kMaxPickerRows) - 1);
}

TEST_CASE_METHOD(SlotPickerFixture, "Two single-unit backends list their rows apart",
                 "[slot_picker]") {
    std::vector<AvailableSlot> s = slots(1);
    AvailableSlot other = s[0];
    other.backend_index = 1;
    s.push_back(other);
    show(s, {});
    const auto label = [](int k) {
        const std::string name = "filament_picker_row_" + std::to_string(k) + "_label";
        return std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, name.c_str())));
    };
    CHECK(label(0) == "1 \xc2\xb7 Slot 1");
    CHECK(label(1) == "2 \xc2\xb7 Slot 1");
}

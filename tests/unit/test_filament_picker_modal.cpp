// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_filament_catalog_picker.h"
#include "ui_modal.h"

#include "../test_fixtures.h"
#include "../test_helpers/filament_picker_test_access.h"
#include "core/update_queue.h"
#include "filament_catalog.h"
#include "material_settings_manager.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::printer::EffectiveFilament;
using helix::ui::FilamentCatalogPickerModal;
using helix::ui::FilamentPickerTestAccess;

TEST_CASE_METHOD(XMLTestFixture, "a tap on a product row picks it and closes the picker",
                 "[filament_picker][lane_material_save]") {
    FilamentCatalogPickerModal modal;
    std::optional<EffectiveFilament> got;
    modal.show(lv_screen_active(), std::string("PLA"),
               [&](const EffectiveFilament& ef) { got = ef; });

    // A highlight the picker moves on its own is not a pick.
    FilamentPickerTestAccess::select_first_product(modal);
    const std::string id = FilamentPickerTestAccess::highlighted_id(modal);
    REQUIRE_FALSE(id.empty());
    REQUIRE_FALSE(got.has_value());

    FilamentPickerTestAccess::tap_row(modal, id);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(got.has_value());
    CHECK(got->id == id);
    CHECK_FALSE(modal.is_visible());
}

namespace {

lv_obj_t* widget_in(lv_obj_t* parent, const char* name) {
    lv_obj_t* found = lv_obj_find_by_name(parent, name);
    REQUIRE(found != nullptr);
    return found;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "picker macro row names the preset material's macro and opens its setting",
                 "[filament_picker][2183]") {
    // Without a macro the row reads "None"; with HEAT_ABS, by whether it heats.
    const bool with_macro = GENERATE(false, true, true);
    const bool heats = GENERATE(true, false);
    CAPTURE(with_macro, heats);
    FilamentCatalogPickerModal modal;
    int opened = 0;
    lv_obj_t* opened_on = nullptr;
    modal.set_macro_callback(
        [&](lv_obj_t* screen) {
            ++opened;
            opened_on = screen;
        },
        with_macro ? "HEAT_ABS" : "", heats);
    modal.show(lv_screen_active(), std::string("ABS"), [](const EffectiveFilament&) {});
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE_FALSE(lv_obj_is_hidden(FilamentPickerTestAccess::macro_row(modal)));
    CHECK(lv_obj_is_hidden(widget_in(modal.dialog(), "preheat_macro_label_heats")) == !heats);
    CHECK(lv_obj_is_hidden(widget_in(modal.dialog(), "preheat_macro_label")) == heats);
    CHECK(lv_obj_is_hidden(widget_in(modal.dialog(), "preheat_macro_none")) == with_macro);
    CHECK(std::string(lv_label_get_text(widget_in(modal.dialog(), "preheat_macro_value"))) ==
          (with_macro ? "HEAT_ABS" : ""));

    FilamentPickerTestAccess::press_macro(modal);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(opened == 1);
    // The row's callback gets the screen the picker was on.
    CHECK(opened_on == lv_screen_active());
    CHECK(ModalStack::instance().top_dialog() == nullptr);
}

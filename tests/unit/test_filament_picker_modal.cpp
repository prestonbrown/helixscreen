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

TEST_CASE_METHOD(XMLTestFixture, "picker clears highlight on vendor change", "[filament_picker]") {
    FilamentCatalogPickerModal modal;
    std::optional<EffectiveFilament> got;
    modal.show(lv_screen_active(), std::string("PLA"),
               [&](const EffectiveFilament& ef) { got = ef; });

    // Highlight a product under the initial (Generic) vendor.
    FilamentPickerTestAccess::select_first_product(modal);
    REQUIRE(!FilamentPickerTestAccess::highlighted_id(modal).empty());

    // Switch the vendor dropdown selection — this rebuilds the list and must drop the
    // stale highlight, since that product row is no longer visible.
    FilamentPickerTestAccess::change_vendor(modal, 1);
    REQUIRE(FilamentPickerTestAccess::highlighted_id(modal).empty());

    REQUIRE_FALSE(got.has_value());
}

TEST_CASE_METHOD(XMLTestFixture, "picker allowed_types narrows the Type list, any letter case",
                 "[filament_picker]") {
    const auto options_for = [](std::optional<std::vector<std::string>> allowed) {
        FilamentCatalogPickerModal modal;
        if (allowed) {
            modal.show(lv_screen_active(), std::nullopt, *allowed, [](const EffectiveFilament&) {});
        } else {
            modal.show(lv_screen_active(), std::nullopt, [](const EffectiveFilament&) {});
        }
        helix::ui::UpdateQueue::instance().drain();
        std::string options = FilamentPickerTestAccess::type_options(modal);
        modal.hide();
        helix::ui::UpdateQueue::instance().drain();
        return options;
    };
    const std::string unfiltered = options_for(std::nullopt);
    REQUIRE_FALSE(unfiltered.empty());

    // The whitelist gates catalog types, not the dropdown's family headings, so "every type"
    // comes from the catalog.
    const auto every = helix::printer::FilamentCatalog::load_full().types_for_brand("Generic");
    REQUIRE_FALSE(every.empty());
    const struct {
        const char* name;
        std::vector<std::string> allowed;
        std::string want;
    } rows[] = {
        {"every type", every, unfiltered},
        {"a subset, sorted", {"PLA", "PETG"}, "PETG\nPLA"},
        // A firmware-supported material stays selectable with no product for it.
        {"no product", {"NONEXISTENT_TYPE"}, "NONEXISTENT_TYPE"},
        {"lower case", {"pla"}, "PLA"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(options_for(row.allowed) == row.want);
    }
}

TEST_CASE_METHOD(XMLTestFixture, "picker shows the reset and macro rows only for their callbacks",
                 "[filament_picker][2183]") {
    {
        FilamentCatalogPickerModal modal;
        modal.show(lv_screen_active(), std::string("PLA"), [](const EffectiveFilament&) {});
        helix::ui::UpdateQueue::instance().drain();
        CHECK(FilamentPickerTestAccess::reset_button_hidden(modal));
        REQUIRE(FilamentPickerTestAccess::macro_row(modal) != nullptr);
        CHECK(lv_obj_is_hidden(FilamentPickerTestAccess::macro_row(modal)));
        modal.hide();
        helix::ui::UpdateQueue::instance().drain();
    }
    FilamentCatalogPickerModal modal;
    bool reset_invoked = false;
    modal.set_reset_callback([&]() { reset_invoked = true; });
    modal.show(lv_screen_active(), std::string("PLA"), [](const EffectiveFilament&) {});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(FilamentPickerTestAccess::reset_button_hidden(modal));
    FilamentPickerTestAccess::press_reset(modal);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(reset_invoked);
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

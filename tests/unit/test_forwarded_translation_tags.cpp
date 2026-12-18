// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_forwarded_translation_tags.cpp
 * @brief A component that hands a literal text prop to a child forwards its
 *        translation tag too, so the child follows a language switch.
 *
 * helix-xml implies a tag from a literal only on the element that receives it
 * (label="Fan" reads as label_tag="Fan"); a component that passes $label on
 * without $label_tag leaves its child in the startup language.
 */

#include "../test_fixtures.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "lvgl/src/others/translation/lv_translation.h"
#include "system_settings_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

struct Forward {
    const char* component;
    const char* prop;
    const char* value; ///< A literal that has a German translation
};

constexpr Forward kForwards[] = {
    {"button_group_item", "text", "All"},
    {"calib_tile", "label", "Bed Mesh"},
    {"chamber_air_target_row", "label", "Exhaust fan speed"},
    {"connecting_state", "text", "Connecting to network..."},
    {"fan_dial", "fan_name", "Part Fan"},
    {"motion_home_button", "text", "All"},
    {"setting_form_dropdown", "label", "Type:"},
    {"setting_form_macro_field", "label", "Off:"},
    {"setting_section_header", "action_button_text", "Add"},
    {"setting_value_row", "description", "Average draw while printing, in watts"},
    {"tour_preview_chip", "text", "Part"},
    {"tour_preview_step", "text", "Bed mesh"},
};

bool shows(lv_obj_t* obj, const std::string& text) {
    if (lv_obj_check_type(obj, &lv_label_class) && text == lv_label_get_text(obj)) {
        return true;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        if (shows(lv_obj_get_child(obj, static_cast<int32_t>(i)), text)) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "a component's forwarded literal follows a language switch",
                 "[xml][translation][i18n]") {
    int n = 0;
    std::string untranslated;
    for (const auto& f : kForwards) {
        helix::SystemSettingsManager::instance().set_language("en");
        helix::ui::UpdateQueue::instance().drain();
        const std::string name = "fwd_tag_probe_" + std::to_string(n++);
        const std::string xml = std::string("<component><view extends=\"lv_obj\" width=\"400\" "
                                            "height=\"300\"><") +
                                f.component + " " + f.prop + "=\"" + f.value +
                                "\"/></view></component>";
        REQUIRE(lv_xml_register_component_from_data(name.c_str(), xml.c_str()) == LV_RESULT_OK);
        auto* root = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), name.c_str(), nullptr));
        REQUIRE(root != nullptr);
        REQUIRE(shows(root, f.value));

        helix::SystemSettingsManager::instance().set_language("de");
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(10);
        const std::string want = lv_tr(f.value);
        REQUIRE(want != f.value);
        if (!shows(root, want)) {
            untranslated += std::string(f.component) + "." + f.prop + " ";
        }
        lv_obj_delete(root);
    }
    CHECK(untranslated == "");
}

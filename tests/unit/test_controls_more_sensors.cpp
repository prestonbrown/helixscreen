// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Controls temperature card's "N more sensors" row, its only sensor output.
// The count is every enabled
// sensor except the chamber one (which has its own row), and tapping the row
// opens the sensors overlay.

#include "../test_helpers/discovery_of_objects.h"
#include "controls_panel_fixture.h"
#include "i18n_plural.h"
#include "printer_state.h"
#include "system_settings_manager.h"
#include "temperature_sensor_manager.h"

#include <cstdio>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::sensors::TemperatureSensorManager;

namespace {

void collect_label_text(lv_obj_t* obj, std::vector<std::string>& out) {
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const char* txt = lv_label_get_text(obj);
        if (txt && txt[0]) {
            out.emplace_back(txt);
        }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        collect_label_text(lv_obj_get_child(obj, static_cast<int32_t>(i)), out);
    }
}

class ControlsMoreSensorsFixture : public ControlsPanelFixture {
  public:
    ControlsMoreSensorsFixture() {
        auto& tsm = TemperatureSensorManager::instance();
        tsm.deinit_subjects();
        tsm.init_subjects();
    }

    ~ControlsMoreSensorsFixture() override {
        TemperatureSensorManager::instance().discover({});
        TemperatureSensorManager::instance().deinit_subjects();
    }

    lv_obj_t* list() {
        lv_obj_t* l = lv_obj_find_by_name(panel_obj, "secondary_temps_list");
        REQUIRE(l != nullptr);
        return l;
    }

    /// The row's caption, or "" when the row is not shown (the chevron glyph
    /// is not a caption).
    std::string caption() {
        if (lv_obj_is_hidden(list())) {
            return "";
        }
        std::vector<std::string> labels;
        collect_label_text(list(), labels);
        for (const auto& t : labels) {
            if (t.size() > 12 && t.compare(t.size() - 12, 12, "more sensors") == 0) {
                return t;
            }
        }
        return "";
    }
};

} // namespace

TEST_CASE_METHOD(ControlsMoreSensorsFixture,
                 "Controls more-sensors row counts every enabled non-chamber sensor",
                 "[controls][temps][more-sensors]") {
    auto discover = [this](const std::vector<std::string>& objects) {
        TemperatureSensorManager::instance().discover(helix::test::discovery_of(objects));
        if (panel_obj) {
            settle();
        }
    };
    discover({"temperature_sensor mcu_temp", "temperature_sensor raspberry_pi",
              "temperature_sensor chamber"});
    build_and_activate();
    CHECK(caption() == "2 more sensors");

    discover({"temperature_sensor mcu_temp", "temperature_sensor raspberry_pi",
              "temperature_fan exhaust_fan", "temperature_sensor chamber"});
    CHECK(caption() == "3 more sensors");

    discover({"temperature_sensor chamber"});
    CHECK(caption().empty());
}

TEST_CASE_METHOD(ControlsMoreSensorsFixture, "Controls more-sensors row follows a language switch",
                 "[controls][temps][more-sensors][i18n]") {
    TemperatureSensorManager::instance().discover(helix::test::discovery_of(
        {"temperature_sensor mcu_temp", "temperature_sensor raspberry_pi"}));
    build_and_activate();
    REQUIRE(caption() == "2 more sensors");

    helix::SystemSettingsManager::instance().set_language("de");
    settle();
    char want[64];
    std::snprintf(want, sizeof(want), helix::ui::tr_plural(nullptr, "%d more sensors", 2), 2);
    REQUIRE(std::string(want) != "2 more sensors");
    lv_obj_t* label = lv_obj_find_by_name(panel_obj, "more_sensors_label");
    REQUIRE(label != nullptr);
    CHECK(std::string(lv_label_get_text(label)) == want);
}

// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_manager.h"
#include "ui_wizard_fan_select.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_subject_registry_isolation.h"
#include "accel_sensor_manager.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "filament_sensor_manager.h"
#include "humidity_sensor_manager.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "printer_state.h"
#include "probe_sensor_manager.h"
#include "settings_manager.h"
#include "subject_managed_panel.h"
#include "temperature_sensor_manager.h"
#include "timelapse_state.h"
#include "tool_state.h"
#include "width_sensor_manager.h"

#include <algorithm>
#include <string_view>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("Every state singleton registers its own cleanup when its subjects come up",
          "[shutdown][self-register]") {
    LVGLTestFixture fixture;
    ScopedSubjectRegistryIsolation isolated;
    using namespace helix::sensors;
    struct Row {
        const char* name;
        void (*down)();
        void (*up)();
    };
    const Row rows[] = {
        {"PrinterState", [] { get_printer_state().deinit_subjects(); },
         [] { get_printer_state().init_subjects(); }},
        {"AmsState", [] { AmsState::instance().deinit_subjects(); },
         [] { AmsState::instance().init_subjects(true); }},
        {"ToolState", [] { ToolState::instance().deinit_subjects(); },
         [] { ToolState::instance().init_subjects(); }},
        {"TimelapseState", [] { TimelapseState::instance().deinit_subjects(); },
         [] { TimelapseState::instance().init_subjects(); }},
        {"FilamentSensorManager", [] { FilamentSensorManager::instance().deinit_subjects(); },
         [] { FilamentSensorManager::instance().init_subjects(); }},
        {"HumiditySensorManager", [] { HumiditySensorManager::instance().deinit_subjects(); },
         [] { HumiditySensorManager::instance().init_subjects(); }},
        {"WidthSensorManager", [] { WidthSensorManager::instance().deinit_subjects(); },
         [] { WidthSensorManager::instance().init_subjects(); }},
        {"ProbeSensorManager", [] { ProbeSensorManager::instance().deinit_subjects(); },
         [] { ProbeSensorManager::instance().init_subjects(); }},
        {"AccelSensorManager", [] { AccelSensorManager::instance().deinit_subjects(); },
         [] { AccelSensorManager::instance().init_subjects(); }},
        {"TemperatureSensorManager", [] { TemperatureSensorManager::instance().deinit_subjects(); },
         [] { TemperatureSensorManager::instance().init_subjects(); }},
        {"NavigationManager", [] { NavigationManager::instance().deinit_subjects(); },
         [] { NavigationManager::instance().init(); }},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        row.down();
        row.up();
        const auto names = StaticSubjectRegistry::instance().names();
        CHECK(std::count(names.begin(), names.end(), row.name) == 1);
        // Later rows observe PrinterState subjects, so it stays up until the end.
        if (std::string_view(row.name) != "PrinterState") {
            row.down();
        }
    }
    get_printer_state().deinit_subjects();
}

// XML names are withdrawn with their owner.

TEST_CASE("SubjectManager::deinit_all leaves a name a successor re-published",
          "[shutdown][xml_name]") {
    LVGLTestFixture fixture;
    helix::Subject old_subject{};
    helix::Subject new_subject{};
    SubjectManager old_owner;
    SubjectManager new_owner;
    old_subject.init_int(0);
    new_subject.init_int(0);
    old_owner.publish("test_publish_successor", &old_subject);
    new_owner.publish("test_publish_successor", &new_subject);

    old_owner.deinit_all();
    REQUIRE(lv_xml_get_subject(nullptr, "test_publish_successor") == &new_subject);

    new_owner.deinit_all();
    REQUIRE(lv_xml_get_subject(nullptr, "test_publish_successor") == nullptr);
}

namespace helix {
void register_clock_widget();
}

// A printer switch deinits widget subjects through StaticSubjectRegistry, which
// withdraws their names; the rebuild binds those names again, so every hook has to
// run on each init, not only the first.
TEST_CASE("init_widget_subjects runs every widget subject hook on each call",
          "[shutdown][xml_name]") {
    LVGLTestFixture fixture;
    auto& widgets = PanelWidgetManager::instance();
    widgets.init_widget_subjects();

    static int calls = 0;
    calls = 0;
    struct RestoreClockHook {
        ~RestoreClockHook() {
            register_clock_widget();
        }
    } restore;
    register_widget_subjects("clock", []() { ++calls; });
    widgets.init_widget_subjects();
    widgets.init_widget_subjects();

    REQUIRE(calls == 2);
}

TEST_CASE("A destroyed wizard step withdraws its XML names", "[shutdown][xml_name]") {
    LVGLTestFixture fixture;
    {
        WizardFanSelectStep step;
        step.init_subjects();
        step.init_subjects(); // a second visit to the step
        REQUIRE(lv_xml_get_subject(nullptr, "part_fan_selected") != nullptr);
    }
    REQUIRE(lv_xml_get_subject(nullptr, "part_fan_selected") == nullptr);
}

TEST_CASE("AmsState deinit withdraws the ams_-prefixed XML names", "[shutdown][xml_name]") {
    LVGLTestFixture fixture;
    ScopedSubjectRegistryIsolation isolated;
    AmsState::instance().deinit_subjects();
    AmsState::instance().init_subjects(true);

    const char* names[] = {
        "ams_supports_bypass",   "ams_bypass_active",         "ams_filament_loaded",
        "ams_filament_runout",   "ams_external_spool_color",  "ams_external_spool_material",
        "ams_system_name",       "ams_slot_0_color",          "ams_unit_0_temp",
        "ams_env_ind_0_visible", "ams_env_ind_detail_visible"};
    for (const char* name : names) {
        INFO(name);
        REQUIRE(lv_xml_get_subject(nullptr, name) != nullptr);
    }

    AmsState::instance().deinit_subjects();

    for (const char* name : names) {
        INFO(name);
        REQUIRE(lv_xml_get_subject(nullptr, name) == nullptr);
    }
}

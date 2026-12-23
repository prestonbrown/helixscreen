// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_nav_manager.h"
#include "ui_spoolman_overlay.h"
#include "ui_wizard_fan_select.h"
#include "ui_wizard_language_chooser.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/scoped_subject_registry_isolation.h"
#include "accel_sensor_manager.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "core/subject_name.h"
#include "filament_sensor_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "humidity_sensor_manager.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "printer_state.h"
#include "probe_sensor_manager.h"
#include "settings_manager.h"
#include "subject_debug_registry.h"
#include "subject_managed_panel.h"
#include "temperature_sensor_manager.h"
#include "timelapse_state.h"
#include "tool_state.h"
#include "width_sensor_manager.h"

#include <lvgl/lvgl.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::SubjectName;
using namespace helix;

// helix::SubjectName interns subject names: one node per distinct text,
//        shared by every handle, freed with the last one.

// The subject macros feed desktop debug tooling (LVGL subject warnings, the
// name lookups below); only the ESP32 firmware may compile the registry out.
static_assert(HELIX_SUBJECT_DEBUG_REGISTRY_ENABLED,
              "the subject debug registry is compiled out of a non-ESP32 build");

TEST_CASE("SubjectName: one node per text, shared by its handles and freed with the last",
          "[subject_name]") {
    const size_t before = SubjectName::pool_size();
    {
        std::string text = "subject_name_probe_shared_node";
        SubjectName a(text);
        SubjectName b(text.c_str());
        CHECK(a == b);
        CHECK(a.c_str() == b.c_str());
        CHECK(a == std::string_view("subject_name_probe_shared_node"));
        CHECK(SubjectName::pool_size() == before + 1);
        SubjectName other("subject_name_probe_other");
        CHECK(other != a);
        CHECK(SubjectName::pool_size() == before + 2);

        b = SubjectName();
        SubjectName moved = std::move(a);
        CHECK(SubjectName::find(text) == moved);
        CHECK(moved.view() == text);
        CHECK(SubjectName::pool_size() == before + 2);
    }
    CHECK(SubjectName::pool_size() == before);
    // find never interns.
    CHECK(SubjectName::find("subject_name_probe_shared_node") == SubjectName());
    CHECK(SubjectName::pool_size() == before);

    // No name reads as empty text.
    SubjectName none;
    CHECK(none.empty());
    CHECK(std::string(none.c_str()).empty());
    CHECK(SubjectName(static_cast<const char*>(nullptr)) == none);
    SubjectName blank("");
    CHECK(blank.empty());
    CHECK(blank != none);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "SubjectDebugRegistry: reverse lookup outlives the caller's name string",
                 "[subject_name][subject_debug][registry]") {
    SubjectDebugRegistry& registry = SubjectDebugRegistry::instance();
    helix::Subject subject;
    helix::subject_init_int(subject, 0);
    const size_t before = SubjectName::pool_size();
    {
        std::string name = std::string("subject_name_probe_") + "dynamic";
        registry.register_subject(subject.get(), name, LV_SUBJECT_TYPE_INT, __FILE__, __LINE__);
    }
    CHECK(registry.lookup_by_name("subject_name_probe_dynamic") == subject.get());
    CHECK(SubjectName::pool_size() == before + 1);

    registry.unregister_subject(subject.get());
    CHECK(registry.lookup_by_name("subject_name_probe_dynamic") == nullptr);
    CHECK(SubjectName::pool_size() == before);
}

// Subject names must leave the XML scope when their owner is torn down.
//
// prestonbrown/helixscreen#1538: an object freed mid-process by
// StaticPanelRegistry::destroy_all() that leaves its names in the global XML
// subject scope makes the next lv_xml_create() that binds one install an
// observer inside freed storage. Registration lives on SubjectManager (names
// recorded at registration, withdrawn before deinit), and deinit_all() is
// hardened against the silent variant where a subject was registered WITHOUT a
// name while still published under one.

namespace helix::ui {
SpoolmanOverlay& get_spoolman_overlay();
} // namespace helix::ui

WizardLanguageChooserStep* get_wizard_language_chooser_step();

TEST_CASE_METHOD(XMLTestFixture,
                 "SubjectManager withdraws a nameless registration that is published anyway",
                 "[subject-scope][1538]") {
    constexpr const char* kName = "nameless_trap_probe";

    helix::Subject subject{};
    subject.init_int(0);

    // The silent variant: published under a name, handed to the manager
    // without it. The raw register plus the debug record model what a
    // previous caller left behind; the manager only sees the one-arg
    // registration.
    lv_xml_register_subject(nullptr, kName, &subject);
    SubjectDebugRegistry::instance().register_subject(&subject, kName, LV_SUBJECT_TYPE_INT,
                                                      __FILE__, __LINE__);

    {
        SubjectManager manager;
        manager.register_subject(&subject);
        manager.deinit_all();
    }

    // The withdrawal is what prevents the next lv_xml_create() from binding
    // freed storage; the debug registry must not answer for the pointer
    // either.
    CHECK(lv_xml_get_subject(nullptr, kName) == nullptr);
    CHECK(SubjectDebugRegistry::instance().lookup(&subject) == nullptr);
}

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

namespace helix {
void register_clock_widget();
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

// Widget observers held while the display sleeps (prestonbrown/helixscreen#2037).
//
// lv_subject_hold_obj_observers() holds the notifications of observers bound to a widget
// and leaves every other observer alone, so data consumers keep seeing each value while
// nobody can see the widgets. The release brings every held widget to the subject's
// current value, once.

namespace {

/// Ends a hold a failing test left on, so the next test starts released.
struct HoldScope {
    HoldScope() {
        lv_subject_hold_obj_observers(true);
    }
    ~HoldScope() {
        lv_subject_hold_obj_observers(false);
    }
    HoldScope(const HoldScope&) = delete;
    HoldScope& operator=(const HoldScope&) = delete;
};

void record_cb(lv_observer_t* observer, lv_subject_t* subject) {
    static_cast<std::vector<int>*>(lv_observer_get_user_data(observer))
        ->push_back(lv_subject_get_int(subject));
}

std::string text_of(lv_obj_t* label) {
    return lv_label_get_text(label);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "a widget deleted while held is not notified by the release",
                 "[observer_hold][sleep]") {
    helix::Subject subject;
    subject.init_int(0);
    lv_obj_t* kept = lv_label_create(test_screen());
    lv_obj_t* doomed = lv_label_create(test_screen());
    lv_label_bind_text(kept, &subject, "%d");
    std::vector<int> doomed_values;
    lv_subject_add_observer_obj(&subject, record_cb, doomed, &doomed_values);
    doomed_values.clear();

    {
        HoldScope hold;
        lv_subject_set_int(&subject, 9);
        REQUIRE(lv_subject_obj_observers_held_count() == 2);
        lv_obj_delete(doomed);
        CHECK(lv_subject_obj_observers_held_count() == 1);
    }

    CHECK(doomed_values.empty());
    CHECK(text_of(kept) == "9");
}

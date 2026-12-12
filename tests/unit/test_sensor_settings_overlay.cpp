// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_sensor_settings_overlay.cpp
 * @brief SensorSettingsOverlay: the sensor_row sections and the chamber
 *        assignment dropdowns, driven through the widgets
 *
 * Sections: every manager with sensors gets one, its static role options equal
 * the manager's offered roles, a role pick maps through RoleSpec, a held role
 * that is not offered stays until the user picks, rows refresh live, and the
 * no-sensors placeholder shows when every count is 0.
 *
 * Chamber dropdowns: build_chamber_assignment_options() has its own tests. These
 * pin the overlay's wiring around it: which discovered objects each dropdown is
 * built from, that a saved assignment discovery did not return renders as its
 * own marked, selected option, and that the change handler maps an option index
 * back to the value it persists (#1528).
 */

#include "ui_settings_sensors.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_sensor_managers.h"
#include "../test_helpers/sensor_manager_test_access.h"
#include "app_globals.h"
#include "chamber_assignment_options.h"
#include "config.h"
#include "core/data_root_resolver.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "filament_sensor_types.h"
#include "input_sensor_manager.h"
#include "input_sensor_types.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "temperature_sensor_manager.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::settings::build_chamber_assignment_options;
using helix::settings::chamber_assignment_labels;

namespace {

constexpr const char* kMissingHeater = "heater_generic ghost_heater";
constexpr const char* kMissingSensor = "temperature_sensor ghost_probe";

/// Puts both chamber assignments and the discovered hardware back, and drops
/// the singleton overlay so the next case builds against its own screen.
class ScopedChamberAssignments {
  public:
    ScopedChamberAssignments()
        : heater_(helix::SettingsManager::instance().get_chamber_heater_assignment()),
          sensor_(helix::SettingsManager::instance().get_chamber_sensor_assignment()) {
        drop_overlay();
    }
    ~ScopedChamberAssignments() {
        drop_overlay();
        helix::SettingsManager::instance().set_chamber_heater_assignment(heater_);
        helix::SettingsManager::instance().set_chamber_sensor_assignment(sensor_);
        get_printer_state().set_hardware(helix::PrinterDiscovery{});
    }
    ScopedChamberAssignments(const ScopedChamberAssignments&) = delete;
    ScopedChamberAssignments& operator=(const ScopedChamberAssignments&) = delete;

  private:
    static void drop_overlay() {
        helix::ui::UpdateQueue::instance().drain();
        StaticPanelRegistry::instance().destroy_all();
        helix::ui::UpdateQueue::instance().drain();
    }

    std::string heater_;
    std::string sensor_;
};

/// A chamber heater leaves discovery's chamber sensor pick empty, so each
/// dropdown's case seeds only the chamber object its role detects.
helix::PrinterDiscovery chamber_discovery(const char* chamber_object) {
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array(
        {"extruder", "heater_bed", chamber_object, "temperature_sensor mcu_temp"}));
    return hw;
}

/// Build the overlay against the test screen and populate it.
lv_obj_t* activate_overlay(lv_obj_t* screen) {
    auto& overlay = helix::settings::get_sensor_settings_overlay();
    overlay.register_callbacks();
    lv_obj_t* root = overlay.create(screen);
    REQUIRE(root != nullptr);
    overlay.on_activate();
    return root;
}

void select_option(lv_obj_t* dropdown, uint32_t index) {
    lv_dropdown_set_selected(dropdown, index);
    lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
}

std::string selected_text(lv_obj_t* dropdown) {
    char buf[128] = {};
    lv_dropdown_get_selected_str(dropdown, buf, sizeof(buf));
    return buf;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Chamber heater dropdown shows an undiscovered saved heater and maps indices",
                 "[sensors][settings][chamber]") {
    ScopedChamberAssignments restore;
    auto& settings = helix::SettingsManager::instance();
    const auto hw = chamber_discovery("heater_generic chamber");
    get_printer_state().set_hardware(hw);
    settings.set_chamber_heater_assignment(kMissingHeater);

    lv_obj_t* root = activate_overlay(test_screen());
    lv_obj_t* dd = lv_obj_find_by_name(root, "chamber_heater_dropdown");
    REQUIRE(dd != nullptr);

    // Only the generic heater is assignable; the bed and extruder are filtered.
    const auto expected = build_chamber_assignment_options(
        {"heater_generic chamber"}, hw.chamber_heater_name(), kMissingHeater, "heater_generic ",
        chamber_assignment_labels());
    REQUIRE(expected.names.size() == 2);
    CHECK(std::string(lv_dropdown_get_options(dd)) == expected.options);
    CHECK(lv_dropdown_get_selected(dd) == expected.selected);
    CHECK(selected_text(dd).find("ghost_heater") != std::string::npos);
    CHECK(selected_text(dd).find(chamber_assignment_labels().not_detected) != std::string::npos);

    select_option(dd, static_cast<uint32_t>(expected.names.size() + 1));
    CHECK(settings.get_chamber_heater_assignment() == "none");

    select_option(dd, 0);
    CHECK(settings.get_chamber_heater_assignment() == "auto");

    select_option(dd, 1);
    CHECK(settings.get_chamber_heater_assignment() == "heater_generic chamber");

    select_option(dd, expected.selected);
    CHECK(settings.get_chamber_heater_assignment() == kMissingHeater);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Chamber sensor dropdown shows an undiscovered saved sensor and maps indices",
                 "[sensors][settings][chamber]") {
    ScopedChamberAssignments restore;
    auto& settings = helix::SettingsManager::instance();
    const auto hw = chamber_discovery("temperature_sensor chamber");
    get_printer_state().set_hardware(hw);
    settings.set_chamber_sensor_assignment(kMissingSensor);

    lv_obj_t* root = activate_overlay(test_screen());
    lv_obj_t* dd = lv_obj_find_by_name(root, "chamber_sensor_dropdown");
    REQUIRE(dd != nullptr);

    REQUIRE_FALSE(hw.chamber_sensor_name().empty());
    const auto expected =
        build_chamber_assignment_options(hw.sensors(), hw.chamber_sensor_name(), kMissingSensor,
                                         "temperature_sensor ", chamber_assignment_labels());
    REQUIRE(expected.names.size() == hw.sensors().size() + 1);
    CHECK(std::string(lv_dropdown_get_options(dd)) == expected.options);
    CHECK(lv_dropdown_get_selected(dd) == expected.selected);
    CHECK(selected_text(dd).find("ghost_probe") != std::string::npos);
    CHECK(selected_text(dd).find(chamber_assignment_labels().not_detected) != std::string::npos);

    select_option(dd, static_cast<uint32_t>(expected.names.size() + 1));
    CHECK(settings.get_chamber_sensor_assignment() == "none");

    select_option(dd, 0);
    CHECK(settings.get_chamber_sensor_assignment() == "auto");

    select_option(dd, 1);
    CHECK(settings.get_chamber_sensor_assignment() == expected.names[0]);

    select_option(dd, expected.selected);
    CHECK(settings.get_chamber_sensor_assignment() == kMissingSensor);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Re-activating the sensor overlay adds no chamber dropdown handlers",
                 "[sensors][settings][chamber]") {
    ScopedChamberAssignments restore;
    get_printer_state().set_hardware(chamber_discovery("heater_generic chamber"));

    lv_obj_t* root = activate_overlay(test_screen());
    lv_obj_t* heater_dd = lv_obj_find_by_name(root, "chamber_heater_dropdown");
    lv_obj_t* sensor_dd = lv_obj_find_by_name(root, "chamber_sensor_dropdown");
    REQUIRE(heater_dd != nullptr);
    REQUIRE(sensor_dd != nullptr);
    const uint32_t heater_handlers = lv_obj_get_event_count(heater_dd);
    const uint32_t sensor_handlers = lv_obj_get_event_count(sensor_dd);

    helix::settings::get_sensor_settings_overlay().on_activate();
    helix::settings::get_sensor_settings_overlay().on_activate();

    CHECK(lv_obj_get_event_count(heater_dd) == heater_handlers);
    CHECK(lv_obj_get_event_count(sensor_dd) == sensor_handlers);

    // The one handler still maps the rebuilt option list.
    select_option(heater_dd, 1);
    CHECK(helix::SettingsManager::instance().get_chamber_heater_assignment() ==
          "heater_generic chamber");
}

// ============================================================================
// sensor_row sections
// ============================================================================

namespace {

using helix::sensors::RoleSpec;
using helix::sensors::SensorEntry;
using helix::sensors::SensorManager;
using helix::sensors::SensorManagerTestAccess;
using helix::settings::SensorRowSection;

std::string read_text(const std::string& path) {
    std::ifstream in(helix::asset_path(path));
    REQUIRE(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

/// Every label text in @p root's tree named @p name.
void collect_labels(lv_obj_t* root, const char* name, std::vector<std::string>& out) {
    const uint32_t n = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < n; ++i) {
        lv_obj_t* child = lv_obj_get_child(root, static_cast<int32_t>(i));
        const char* child_name = lv_obj_get_name(child);
        if (child_name && std::strcmp(child_name, name) == 0 &&
            lv_obj_check_type(child, &lv_label_class)) {
            out.emplace_back(lv_label_get_text(child));
        }
        collect_labels(child, name, out);
    }
}

bool hidden_up_to(lv_obj_t* obj, lv_obj_t* root) {
    for (; obj && obj != root; obj = lv_obj_get_parent(obj)) {
        if (lv_obj_is_hidden(obj)) {
            return true;
        }
    }
    return false;
}

/// The role_options a section's sensor_row carries in sensors_overlay.xml, split.
std::vector<std::string> xml_role_options(const std::string& xml, const std::string& slug) {
    const std::string anchor = "<sensor_row section=\"" + slug + "\"";
    const size_t at = xml.find(anchor);
    REQUIRE(at != std::string::npos);
    const size_t end = xml.find("/>", at);
    const std::string tag = xml.substr(at, end - at);
    std::vector<std::string> out;
    const std::string key = "role_options=\"";
    const size_t k = tag.find(key);
    if (k == std::string::npos) {
        return out;
    }
    std::string value = tag.substr(k + key.size(), tag.find('"', k + key.size()) - k - key.size());
    size_t pos = 0;
    while (true) {
        const size_t nl = value.find("&#10;", pos);
        out.push_back(value.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        if (nl == std::string::npos) {
            break;
        }
        pos = nl + 5;
    }
    return out;
}

/// A manager Settings can list without PrinterDiscovery: roles out of enum
/// order and a role it holds but does not offer.
class RowTestManager : public SensorManager {
  public:
    static constexpr uint8_t kFirst = 1;
    static constexpr uint8_t kHidden = 2;
    static constexpr uint8_t kThird = 3;

    RowTestManager() : SensorManager(options_for()) {}

    void set_entries(std::vector<SensorEntry> entries) {
        SensorManagerTestAccess::reconcile(*this, std::move(entries));
    }

  protected:
    void register_subjects(SubjectManager& /*subjects*/) override {}
    void refresh_subjects() override {}
    bool parse_status(const nlohmann::json& /*status*/) override {
        return false;
    }

  private:
    static Options options_for() {
        Options o;
        o.name = "RowTestManager";
        o.count_subject = "rowtest_sensor_count";
        o.revision_subject = "rowtest_sensor_revision";
        o.from_printer_discovery = false;
        o.settings_section = "rowtest";
        o.roles = {{0, "none", "None", false, true},
                   {kThird, "third", "Third", true, true},
                   {kHidden, "hidden", "Hidden", false, false},
                   {kFirst, "first", "First", true, true}};
        return o;
    }
};

SensorEntry row_entry(const char* name, uint8_t role) {
    SensorEntry e;
    e.klipper_name = name;
    e.display_name = name;
    e.role = role;
    e.available = true;
    return e;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Sensor settings: every manager with sensors gets a section",
                 "[sensors][settings]") {
    const std::string xml = read_text("ui_xml/sensors_overlay.xml");
    for (auto* m : helix::sensors::sensor_managers()) {
        if (!m->settings_section()) {
            // Only SensorState, which has no roles and no rows, stays out.
            CHECK(std::string(m->name()) == "SensorState");
            continue;
        }
        const std::string slug = m->settings_section();
        INFO(slug);
        CHECK(xml.find("<repeat count=\"sensor_" + slug + "_row_count\">") != std::string::npos);
        CHECK(xml.find("<sensor_row section=\"" + slug + "\"") != std::string::npos);
    }

    ScopedSensorManagers sensors(every_kind_discovery());
    lv_obj_t* root = activate_overlay(test_screen());
    auto& overlay = helix::settings::get_sensor_settings_overlay();

    std::vector<std::string> names;
    collect_labels(root, "name_label", names);
    for (auto* m : helix::sensors::sensor_managers()) {
        if (!m->settings_section()) {
            continue;
        }
        INFO(m->settings_section());
        REQUIRE(m->sensor_count() > 0);
        SensorRowSection* section = overlay.section(m->settings_section());
        REQUIRE(section != nullptr);
        REQUIRE(section->row_count() > 0);
        CHECK(std::find(names.begin(), names.end(), m->row(0).name) != names.end());
    }
    CHECK(hidden_up_to(lv_obj_find_by_name(root, "no_sensors_placeholder"), root));
}

TEST_CASE("Sensor settings: section role_options match offered_roles", "[sensors][settings]") {
    const std::string xml = read_text("ui_xml/sensors_overlay.xml");
    const std::string en = read_text("translations/en.yml");
    for (auto* m : helix::sensors::sensor_managers()) {
        if (!m->settings_section()) {
            continue;
        }
        INFO(m->settings_section());
        std::vector<std::string> expected;
        for (uint8_t id : m->offered_roles()) {
            const auto& roles = SensorManagerTestAccess::roles(*m);
            const auto spec = std::find_if(roles.begin(), roles.end(),
                                           [id](const RoleSpec& r) { return r.id == id; });
            REQUIRE(spec != roles.end());
            expected.emplace_back(spec->label_key);
            // A label key is a real translation key, so options_tag translates it.
            CHECK(en.find("\n  " + std::string(spec->label_key) + ": ") != std::string::npos);
        }
        CHECK(xml_role_options(xml, m->settings_section()) == expected);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Sensor settings: editing a role saves through RoleSpec, not enum order",
                 "[sensors][settings]") {
    // Offered order None, Third, First: option 1 is role 3, option 2 is role 1.
    RowTestManager manager;
    manager.init_subjects();
    manager.set_entries({row_entry("rowtest a", 0)});
    {
        SubjectManager subjects;
        SensorRowSection section(manager, subjects);
        section.fill(manager);
        section.pick_role(0, 1);
        CHECK(manager.entries()[0].role == RowTestManager::kThird);
        section.pick_role(0, 2);
        CHECK(manager.entries()[0].role == RowTestManager::kFirst);
        section.pick_role(0, 3); // past the options: ignored
        CHECK(manager.entries()[0].role == RowTestManager::kFirst);
        subjects.deinit_all(); // the section's subjects die before the manager does
    }
    manager.deinit_subjects();

    // Through the real dropdown: the filament pick lands as the role and is saved.
    ScopedSensorManagers sensors(every_kind_discovery());
    lv_obj_t* root = activate_overlay(test_screen());
    lv_obj_t* list = lv_obj_find_by_name(root, "switch_sensors_list");
    REQUIRE(list != nullptr);
    lv_obj_t* dd = lv_obj_find_by_name(list, "role_dropdown");
    REQUIRE(dd != nullptr);
    CHECK(std::string(lv_dropdown_get_options(dd)) == "None\nRunout\nToolhead\nEntry");
    select_option(dd, 2);
    auto& filament = helix::FilamentSensorManager::instance();
    CHECK(filament.entries()[0].role == static_cast<uint8_t>(helix::FilamentSensorRole::TOOLHEAD));
    const auto saved = SensorManagerTestAccess::settings_json(filament);
    CHECK(saved["sensors"][0]["role"] == "toolhead");
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Sensor settings: a held role that is not offered shows as text and stays "
                 "until changed",
                 "[sensors][settings]") {
    helix::settings::get_sensor_settings_overlay().register_callbacks();
    RowTestManager manager;
    manager.init_subjects();
    manager.set_entries({row_entry("rowtest held", RowTestManager::kHidden)});
    {
        SubjectManager subjects;
        SensorRowSection section(manager, subjects);
        section.fill(manager);

        const char* attrs[] = {
            "section", "rowtest", "index", "0", "role_options", "None\nThird\nFirst", nullptr};
        auto* row = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "sensor_row", attrs));
        REQUIRE(row != nullptr);
        process_lvgl(20);
        lv_obj_t* held = lv_obj_find_by_name(row, "held_role_label");
        lv_obj_t* dd = lv_obj_find_by_name(row, "role_dropdown");
        lv_obj_t* unset = lv_obj_find_by_name(row, "unset_role_dropdown");
        REQUIRE(held != nullptr);
        REQUIRE(dd != nullptr);
        REQUIRE(unset != nullptr);
        CHECK_FALSE(hidden_up_to(held, row));
        const std::string held_text = lv_label_get_text(held);
        CHECK_FALSE(held_text.empty());
        // No offered role reads as chosen: the placeholder after them is selected.
        CHECK(hidden_up_to(dd, row));
        CHECK_FALSE(hidden_up_to(unset, row));
        CHECK(lv_dropdown_get_selected(unset) == 3);
        CHECK(selected_text(unset) == "-");

        // A refill (any revision) leaves the held role alone.
        section.fill(manager);
        process_lvgl(10);
        CHECK(manager.entries()[0].role == RowTestManager::kHidden);
        CHECK(std::string(lv_label_get_text(held)) == held_text);

        // Picking the placeholder changes nothing.
        select_option(unset, 3);
        CHECK(manager.entries()[0].role == RowTestManager::kHidden);

        // Any offered option replaces it.
        select_option(unset, 1);
        CHECK(manager.entries()[0].role == RowTestManager::kThird);
        section.fill(manager);
        process_lvgl(10);
        CHECK(hidden_up_to(held, row));
        CHECK(hidden_up_to(unset, row));
        CHECK_FALSE(hidden_up_to(dd, row));
        CHECK(lv_dropdown_get_selected(dd) == 1);
        lv_obj_delete(row);
        subjects.deinit_all(); // the section's subjects die before the manager does
    }
    manager.deinit_subjects();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Sensor settings: input door state updates live while the overlay is open",
                 "[sensors][settings][input_sensors]") {
    ScopedSensorManagers sensors(every_kind_discovery());
    auto& input = helix::sensors::InputSensorManager::instance();
    input.set_role("gcode_button frontDoor",
                   static_cast<uint8_t>(helix::sensors::InputSensorRole::DOOR));
    input.update_from_status({{"gcode_button frontDoor", {{"state", "PRESSED"}}}});
    lv_obj_t* root = activate_overlay(test_screen());
    ScopedSensorManagers::drain();
    lv_obj_t* list = lv_obj_find_by_name(root, "input_sensors_list");
    REQUIRE(list != nullptr);
    lv_obj_t* state = lv_obj_find_by_name(list, "state_label");
    REQUIRE(state != nullptr);
    const std::string closed_text = lv_label_get_text(state);
    CHECK_FALSE(closed_text.empty());

    input.update_from_status({{"gcode_button frontDoor", {{"state", "RELEASED"}}}});
    ScopedSensorManagers::drain();
    process_lvgl(10);
    state = lv_obj_find_by_name(list, "state_label");
    REQUIRE(state != nullptr);
    CHECK_FALSE(std::string(lv_label_get_text(state)).empty());
    CHECK(std::string(lv_label_get_text(state)) != closed_text);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Sensor settings: the no-sensors placeholder shows when every count is 0",
                 "[sensors][settings]") {
    ScopedSensorManagers sensors{helix::PrinterDiscovery{}};
    lv_obj_t* root = activate_overlay(test_screen());
    lv_obj_t* placeholder = lv_obj_find_by_name(root, "no_sensors_placeholder");
    REQUIRE(placeholder != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(placeholder));

    // One sensor appearing while the overlay is open hides it.
    helix::sensors::InputSensorManager::instance().discover(every_kind_discovery());
    ScopedSensorManagers::drain();
    CHECK(lv_obj_is_hidden(placeholder));
}

// Switch sensors a filament system owns are listed nowhere in Settings, so a
// printer whose every switch sensor is one shows no switch section and no
// monitoring toggle over an empty list.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Sensor settings: switch sensors a filament system owns leave no empty section",
                 "[sensors][settings][filament_sensor]") {
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array(
        {"extruder", "filament_switch_sensor lane_1", "filament_switch_sensor slot_2"}));
    ScopedSensorManagers sensors(hw);
    REQUIRE(helix::FilamentSensorManager::instance().sensor_count() == 2);

    lv_obj_t* root = activate_overlay(test_screen());
    auto& overlay = helix::settings::get_sensor_settings_overlay();
    SensorRowSection* section = overlay.section("filament");
    REQUIRE(section != nullptr);
    REQUIRE(section->row_count() == 0);

    lv_obj_t* switches = lv_obj_find_by_name(root, "switch_sensors_section");
    REQUIRE(switches != nullptr);
    CHECK(lv_obj_is_hidden(switches));
    // Nothing is listed anywhere, so the placeholder says so.
    lv_obj_t* placeholder = lv_obj_find_by_name(root, "no_sensors_placeholder");
    REQUIRE(placeholder != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(placeholder));
}

// Temperature rows show no reading, so a status frame refills nothing; a change
// to the entries still does.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Sensor settings: a temperature status update does not refill the section",
                 "[sensors][settings][temperature]") {
    ScopedSensorManagers sensors(every_kind_discovery());
    activate_overlay(test_screen());
    ScopedSensorManagers::drain();
    lv_subject_t* name0 = lv_xml_get_subject(nullptr, "sensor_temp_row_name_0");
    REQUIRE(name0 != nullptr);
    const std::string filled = lv_subject_get_string(name0);
    REQUIRE_FALSE(filled.empty());
    lv_subject_set_string(name0, "untouched");

    auto& temps = helix::sensors::TemperatureSensorManager::instance();
    temps.update_from_status({{"temperature_sensor mcu_temp", {{"temperature", 41.5}}}});
    ScopedSensorManagers::drain();
    CHECK(std::string(lv_subject_get_string(name0)) == "untouched");

    temps.set_enabled("temperature_sensor mcu_temp", false);
    ScopedSensorManagers::drain();
    CHECK(std::string(lv_subject_get_string(name0)) == filled);
}

// Rows follow get_sensors_sorted(): chamber, MCU, host, drivers, then auxiliary.
TEST_CASE_METHOD(LVGLUITestFixture, "Sensor settings: temperature rows are in priority order",
                 "[sensors][settings][temperature]") {
    helix::PrinterDiscovery hw;
    hw.parse_objects(
        nlohmann::json::array({"temperature_sensor zz_aux", "tmc2240 stepper_x",
                               "temperature_sensor raspberry_pi", "temperature_sensor mcu_temp"}));
    ScopedSensorManagers sensors(hw);
    auto& temps = helix::sensors::TemperatureSensorManager::instance();
    const auto sorted = temps.get_sensors_sorted();
    std::vector<std::string> expected;
    for (const auto& s : sorted) {
        expected.push_back(s.klipper_name);
    }
    REQUIRE(expected.front() != "temperature_sensor zz_aux");

    const auto all = temps.entries();
    std::vector<std::string> rows;
    for (const size_t i : temps.settings_rows()) {
        rows.push_back(all[i].klipper_name);
    }
    CHECK(rows == expected);
}

// No card ends in a divider with nothing below it.
TEST_CASE_METHOD(LVGLUITestFixture, "Sensor settings: no section's last row draws a divider",
                 "[sensors][settings]") {
    ScopedSensorManagers sensors(every_kind_discovery());
    lv_obj_t* root = activate_overlay(test_screen());
    ScopedSensorManagers::drain();
    process_lvgl(20);
    for (const char* list : {"switch_sensors_list", "input_sensors_list", "temp_sensors_list"}) {
        INFO(list);
        lv_obj_t* container = lv_obj_find_by_name(root, list);
        REQUIRE(container != nullptr);
        const uint32_t n = lv_obj_get_child_count(container);
        REQUIRE(n > 0);
        for (uint32_t i = 0; i < n; ++i) {
            lv_obj_t* divider = lv_obj_find_by_name(
                lv_obj_get_child(container, static_cast<int32_t>(i)), "row_divider");
            REQUIRE(divider != nullptr);
            CHECK(hidden_up_to(divider, root) == (i + 1 == n));
        }
    }
}

// ============================================================================
// Toggles, clicked on the real switches
// ============================================================================

namespace {

void flip_switch(lv_obj_t* sw, bool on) {
    if (on) {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    } else {
        lv_obj_remove_state(sw, LV_STATE_CHECKED);
    }
    lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
}

} // namespace

TEST_CASE_METHOD(
    LVGLUITestFixture,
    "Sensor settings: a switch sensor's Enabled toggle appears with a role and is saved",
    "[sensors][settings][ui_interaction]") {
    ScopedSensorManagers sensors(every_kind_discovery());
    lv_obj_t* root = activate_overlay(test_screen());
    lv_obj_t* list = lv_obj_find_by_name(root, "switch_sensors_list");
    REQUIRE(list != nullptr);
    // Enabled means nothing for a sensor with no role.
    select_option(lv_obj_find_by_name(list, "role_dropdown"), 0);
    ScopedSensorManagers::drain();
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(list, "row_toggle_group")));

    select_option(lv_obj_find_by_name(list, "role_dropdown"), 2);
    ScopedSensorManagers::drain();
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(list, "row_toggle_group")));

    auto& filament = helix::FilamentSensorManager::instance();
    REQUIRE(filament.entries()[0].enabled);
    flip_switch(lv_obj_find_by_name(list, "row_toggle"), false);
    ScopedSensorManagers::drain();
    CHECK_FALSE(filament.entries()[0].enabled);
    CHECK(SensorManagerTestAccess::settings_json(filament)["sensors"][0]["enabled"] == false);

    flip_switch(lv_obj_find_by_name(list, "row_toggle"), true);
    CHECK(filament.entries()[0].enabled);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Sensor settings: the switch master toggle sets and saves monitoring",
                 "[sensors][settings][ui_interaction]") {
    ScopedSensorManagers sensors(every_kind_discovery());
    auto& filament = helix::FilamentSensorManager::instance();
    filament.set_master_enabled(true);
    lv_obj_t* root = activate_overlay(test_screen());
    ScopedSensorManagers::drain();
    lv_obj_t* master = lv_obj_find_by_name(root, "switch_master_toggle");
    REQUIRE(master != nullptr);
    CHECK(lv_obj_has_state(master, LV_STATE_CHECKED));

    flip_switch(master, false);
    CHECK_FALSE(filament.is_master_enabled());
    CHECK(SensorManagerTestAccess::settings_json(filament)["master_enabled"] == false);

    flip_switch(master, true);
    CHECK(filament.is_master_enabled());
    filament.set_master_enabled(true);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Sensor settings: the door check toggle and an input's Invert toggle are saved",
                 "[sensors][settings][input_sensors][ui_interaction]") {
    ScopedSensorManagers sensors(every_kind_discovery());
    auto& input = helix::sensors::InputSensorManager::instance();
    const bool door_check_before = input.door_check_enabled();
    lv_obj_t* root = activate_overlay(test_screen());
    ScopedSensorManagers::drain();

    lv_obj_t* door = lv_obj_find_by_name(root, "door_check_toggle");
    REQUIRE(door != nullptr);
    flip_switch(door, !door_check_before);
    CHECK(input.door_check_enabled() == !door_check_before);
    CHECK(SensorManagerTestAccess::settings_json(input)["door_check"] == !door_check_before);

    lv_obj_t* list = lv_obj_find_by_name(root, "input_sensors_list");
    REQUIRE(list != nullptr);
    REQUIRE_FALSE(input.row(0).toggle_value);
    flip_switch(lv_obj_find_by_name(list, "row_toggle"), true);
    CHECK(input.row(0).toggle_value);
    input.set_door_check_enabled(door_check_before);
}

namespace {

/// Saved filament settings for one case, put back (and the missing holders they made
/// forgotten) on the way out.
class ScopedSavedFilamentSensors {
  public:
    explicit ScopedSavedFilamentSensors(const nlohmann::json& sensors) : saved_(slot()) {
        slot() = nlohmann::json{{"sensors", sensors}};
        helix::FilamentSensorManager::instance().load_settings();
    }
    ~ScopedSavedFilamentSensors() {
        slot() = saved_;
        helix::FilamentSensorManager::instance().forget_printer();
    }
    ScopedSavedFilamentSensors(const ScopedSavedFilamentSensors&) = delete;
    ScopedSavedFilamentSensors& operator=(const ScopedSavedFilamentSensors&) = delete;

  private:
    static nlohmann::json& slot() {
        helix::Config* config = helix::Config::get_instance();
        return config->get_json(config->df() + "filament_sensors");
    }
    nlohmann::json saved_;
};

nlohmann::json saved_sensor(const std::string& name, const std::string& role) {
    return {{"klipper_name", name}, {"role", role}, {"enabled", true}, {"type", "switch"}};
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Sensor settings: a missing role holder is listed, a filament system's is not",
                 "[sensors][settings][filament_sensor][missing_role]") {
    ScopedSensorManagers sensors(every_kind_discovery());
    ScopedSavedFilamentSensors saved(
        nlohmann::json::array({saved_sensor("filament_switch_sensor runout", "none"),
                               saved_sensor("filament_switch_sensor extruder_sensor", "toolhead"),
                               saved_sensor("filament_switch_sensor lane_3", "runout")}));
    auto& filament = helix::FilamentSensorManager::instance();
    REQUIRE(filament.missing_role_holders().size() == 2);

    activate_overlay(test_screen());
    SensorRowSection* section = helix::settings::get_sensor_settings_overlay().section("filament");
    REQUIRE(section != nullptr);
    // The live sensor, then the missing holder; the lane sensor is its system's.
    CHECK(section->row_count() == 2);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "sensor_filament_row_alert_1")) == 1);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Sensor settings: picking the role a sensor already holds changes nothing",
                 "[sensors][settings][filament_sensor][missing_role]") {
    ScopedSensorManagers sensors(every_kind_discovery());
    ScopedSavedFilamentSensors saved(
        nlohmann::json::array({saved_sensor("filament_switch_sensor runout", "runout"),
                               saved_sensor("filament_switch_sensor extruder_sensor", "runout")}));
    auto& filament = helix::FilamentSensorManager::instance();
    REQUIRE(filament.missing_role_holders().size() == 1);

    // Runout is option 1: a re-tap on the live holder must not drop the missing one.
    CHECK_FALSE(helix::settings::apply_sensor_role(filament, "filament_switch_sensor runout", 1));
    CHECK(filament.missing_role_holders().size() == 1);
    CHECK_FALSE(
        helix::settings::apply_sensor_role(filament, "filament_switch_sensor extruder_sensor", 1));
    CHECK(filament.missing_role_holders().size() == 1);
}

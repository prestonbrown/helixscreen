// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/config_test_access.h"
#include "../test_helpers/fresh_printer_state.h"
#include "../test_helpers/notice_capture.h"
#include "../test_helpers/sensor_manager_test_access.h"
#include "../test_helpers/subject_notifications.h"
#include "config.h"
#include "filament_sensor_manager.h"
#include "filament_sensor_types.h"
#include "hardware_inventory.h"
#include "hardware_role_registry.h"
#include "hardware_validator.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_hardware_validation_state.h"
#include "printer_state.h"
#include "wizard_config_paths.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;
using namespace helix;
using helix::inventory::Stored;

namespace {

bool lists(const std::vector<HardwareIssue>& issues, const std::string& name) {
    return std::any_of(issues.begin(), issues.end(),
                       [&](const HardwareIssue& i) { return i.hardware_name == name; });
}

// FilamentSensorManager reads the process-wide Config, so the saved sensor goes there.
void seed_saved_filament_sensors(const std::string& klipper_name) {
    Config* global = Config::get_instance();
    global->get_json(global->df() + "filament_sensors") = {
        {"sensors", json::array({{{"klipper_name", klipper_name},
                                  {"role", "runout"},
                                  {"enabled", true},
                                  {"type", "switch"}}})}};
}

void clear_saved_filament_sensors() {
    Config* global = Config::get_instance();
    global->get_json(global->df() + "filament_sensors") = json::object();
}

} // namespace

namespace helix {
class ValidatorFixture {
  public:
    ValidatorFixture() {
        inventory::MissingNoticeGate::instance().reset();
        clear_saved_filament_sensors();
        client.set_heaters({"extruder", "heater_bed"});
        client.set_fans({"fan"});
        client.set_leds({});
        client.set_filament_sensors({});
        printer(json::object());
    }
    ~ValidatorFixture() {
        inventory::MissingNoticeGate::instance().reset();
        clear_saved_filament_sensors();
    }

  protected:
    Config config;
    MoonrakerClientMock client;

    void printer(const json& extra) {
        json p = {{"moonraker_host", "127.0.0.1"},
                  {"moonraker_port", 7125},
                  {"fans", {{"part", "fan"}}},
                  {"heaters", {{"hotend", "extruder"}, {"bed", "heater_bed"}}}};
        p.update(extra);
        setup_printer_data(config, p);
    }

    /// One discovery as the app runs it: validate, then the notice it earns.
    HardwareValidationResult connect(size_t* notice_count = nullptr,
                                     std::string* message = nullptr) {
        helix::test::ScopedNoticeCapture notices;
        HardwareValidator validator;
        auto result = validator.validate(&config, client.hardware());
        validator.notify_user(result);
        if (notice_count) {
            *notice_count = notices.all().size();
        }
        if (message && !notices.all().empty()) {
            *message = notices.all()[0].message;
        }
        return result;
    }

    std::optional<Stored> stored(const std::string& name) {
        return inventory::Inventory::load(config).stored(name);
    }
};
} // namespace helix

TEST_CASE_METHOD(ValidatorFixture, "A new item gets one notice, ever", "[hardware][validator]") {
    client.set_fans({"fan", "controller_fan electronics", "fan_generic bed_fans"});

    size_t count = 0;
    std::string message;
    auto first = connect(&count, &message);
    CHECK(lists(first.newly_discovered, "controller_fan electronics"));
    CHECK(lists(first.newly_discovered, "fan_generic bed_fans"));
    CHECK_FALSE(lists(first.newly_discovered, "fan")); // in use
    REQUIRE(count == 1);
    // One notice counts every new item of the discovery.
    CHECK(message == std::to_string(first.newly_discovered.size()) + " new items found");

    // A reconnect, and a later boot: still listed, never announced again.
    auto second = connect(&count);
    CHECK(lists(second.newly_discovered, "fan_generic bed_fans"));
    CHECK(count == 0);
    inventory::MissingNoticeGate::instance().reset();
    connect(&count);
    CHECK(count == 0);

    // Answering an item takes it off the new list.
    HardwareValidator::set_inventory_state(&config, "fan_generic bed_fans", Stored::Acknowledged);
    CHECK_FALSE(lists(connect().newly_discovered, "fan_generic bed_fans"));
}

TEST_CASE_METHOD(ValidatorFixture, "A missing acknowledged item warns once per boot until resolved",
                 "[hardware][validator]") {
    client.set_leds({"neopixel lights"});
    connect();
    HardwareValidator::set_inventory_state(&config, "neopixel lights", Stored::Acknowledged);

    client.set_leds({});
    size_t count = 0;
    std::string message;
    CHECK(lists(connect(&count, &message).expected_missing, "neopixel lights"));
    CHECK(count == 1);
    CHECK(message == "1 configured item not found");

    // A reconnect in the same boot stays quiet but still lists it.
    CHECK(lists(connect(&count).expected_missing, "neopixel lights"));
    CHECK(count == 0);

    // The next boot warns again.
    inventory::MissingNoticeGate::instance().reset();
    connect(&count);
    CHECK(count == 1);

    SECTION("until it comes back") {
        client.set_leds({"neopixel lights"});
        inventory::MissingNoticeGate::instance().reset();
        CHECK_FALSE(lists(connect(&count).expected_missing, "neopixel lights"));
        CHECK(count == 0);
    }
    SECTION("until it is ignored") {
        HardwareValidator::set_inventory_state(&config, "neopixel lights", Stored::Ignored);
        inventory::MissingNoticeGate::instance().reset();
        CHECK_FALSE(lists(connect(&count).expected_missing, "neopixel lights"));
        CHECK(count == 0);
    }
}

TEST_CASE_METHOD(ValidatorFixture, "A saved filament sensor that disappeared is flagged",
                 "[hardware][validator]") {
    seed_saved_filament_sensors("filament_switch_sensor runout");
    client.set_filament_sensors({"filament_switch_sensor runout"});
    connect();
    client.set_filament_sensors({});
    CHECK(lists(connect().expected_missing, "filament_switch_sensor runout"));
}

TEST_CASE_METHOD(ValidatorFixture,
                 "A missing extruder is critical and announced once per boot unless ignored",
                 "[hardware][validator]") {
    client.set_heaters({"heater_bed"});
    auto errors = [&] {
        helix::test::ScopedNoticeCapture notices;
        HardwareValidator validator;
        validator.notify_user(validator.validate(&config, client.hardware()));
        return std::count_if(notices.all().begin(), notices.all().end(),
                             [](const auto& n) { return n.severity == NoticeSeverity::ERROR; });
    };
    CHECK(errors() == 1);
    CHECK(errors() == 0);                             // a reconnect
    inventory::MissingNoticeGate::instance().reset(); // the next boot
    CHECK(errors() == 1);
    REQUIRE(connect().has_critical());
    HardwareValidator::set_inventory_state(&config, "extruder", Stored::Ignored);
    CHECK_FALSE(connect().has_critical());

    // A printer with no kinematics has no extruder to miss.
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"heater_bed"}));
    hw.parse_config_keys(json{{"printer", {{"kinematics", "none"}}}});
    CHECK_FALSE(HardwareValidator().validate(nullptr, hw).has_critical());
}

TEST_CASE_METHOD(
    ValidatorFixture,
    "A filament system's own sensors and roleless temperature sensors are never missing",
    "[hardware][validator]") {
    const std::vector<std::string> owned = {
        "filament_switch_sensor Ace2_1_hub_Hub", "filament_switch_sensor virtual_bypass",
        "filament_switch_sensor quiet_mode", "filament_switch_sensor extruder_tool_start"};
    const std::string roleless = "temperature_sensor motor_X_MCU";
    const std::string chamber = "temperature_sensor enclosure";
    const std::string gone = "filament_switch_sensor toolhead_sensor";

    inventory::Inventory seeded;
    for (const auto& name : owned) {
        seeded.set(name, Stored::Acknowledged);
    }
    seeded.set(gone, Stored::Acknowledged);
    seeded.set(roleless, Stored::Acknowledged);
    seeded.set(chamber, Stored::Acknowledged);
    seeded.store(config);
    config.set<std::string>(config.df() + helix::wizard::CHAMBER_SENSOR, chamber);

    // The AFC objects of an ACE 2 printer: <extruder>_tool_start is owned through the
    // AFC extruder, so the fixture needs one.
    client.set_additional_objects(
        {"AFC", "AFC_ACE2 Ace2_1", "AFC_extruder extruder", "AFC_hub Ace2_1_hub"});
    client.set_filament_sensors(owned);
    REQUIRE(client.hardware().mmu_type() == AmsType::AFC);
    const auto result = connect();

    for (const auto& name : owned) {
        CHECK_FALSE(lists(result.expected_missing, name));
    }
    CHECK(lists(result.expected_missing, gone));
    CHECK_FALSE(lists(result.expected_missing, roleless));
    CHECK(lists(result.expected_missing, chamber));

    client.set_filament_sensors(
        {"filament_switch_sensor tool_start", "filament_switch_sensor tool_end"});
    const auto later = connect();
    CHECK_FALSE(lists(later.newly_discovered, "filament_switch_sensor tool_start"));
    CHECK_FALSE(lists(later.newly_discovered, "filament_switch_sensor tool_end"));
}

TEST_CASE_METHOD(ValidatorFixture, "A detected filament system that goes away warns",
                 "[hardware][validator]") {
    client.set_additional_objects({"AFC"});
    connect();
    REQUIRE(stored("AFC") == Stored::Acknowledged);
    client.set_additional_objects({});
    CHECK(lists(connect().expected_missing, "AFC"));
}

TEST_CASE_METHOD(ValidatorFixture, "Accepting discovered hardware makes none of it new",
                 "[hardware][validator]") {
    client.set_fans({"fan", "fan_generic bed_fans"});
    client.set_leds({"neopixel lights"});
    // A discovery while setup ran has already recorded them New.
    REQUIRE_FALSE(connect().newly_discovered.empty());
    CHECK(HardwareValidator::acknowledge_discovered_hardware(&config, client.hardware()) > 0);
    size_t count = 0;
    CHECK(connect(&count).newly_discovered.empty());
    CHECK(count == 0);
    CHECK(HardwareValidator::acknowledge_discovered_hardware(&config, client.hardware()) == 0);
}

TEST_CASE_METHOD(ValidatorFixture, "Missing and new hardware each get their notice",
                 "[hardware][validator]") {
    client.set_leds({"neopixel lights"});
    connect();
    HardwareValidator::set_inventory_state(&config, "neopixel lights", Stored::Acknowledged);

    // A board swap: the light is gone and a fan is new, in one discovery.
    client.set_leds({});
    client.set_fans({"fan", "fan_generic board_fan"});
    helix::test::ScopedNoticeCapture notices;
    HardwareValidator validator;
    validator.notify_user(validator.validate(&config, client.hardware()));

    bool warned = false;
    bool told_new = false;
    for (const auto& n : notices.all()) {
        warned = warned || n.severity == NoticeSeverity::WARNING;
        told_new = told_new || n.severity == NoticeSeverity::INFO;
    }
    CHECK(warned);
    CHECK(told_new);
}

// A sensor role held by a sensor discovery no longer lists

namespace {

constexpr const char* kGoneSensor = "filament_switch_sensor extruder_sensor";
constexpr const char* kLiveSensor = "filament_switch_sensor toolhead_switch";

/// The filament manager's discovery and settings pass, as a connect runs it.
void discover_filament_sensors(MoonrakerClientMock& client, const std::vector<std::string>& names) {
    client.set_filament_sensors(names);
    auto& fsm = FilamentSensorManager::instance();
    fsm.discover(client.hardware());
    fsm.load_settings();
}

/// Runs every sensor manager in sync mode on a printer of its own, and forgets that
/// printer on the way out, so no other case sees its missing holders.
struct ScopedFilamentPrinter {
    ScopedFilamentPrinter() {
        for (auto* m : sensors::sensor_managers()) {
            was_sync.push_back(sensors::SensorManagerTestAccess::sync_mode(*m));
            m->set_sync_mode(true);
            m->forget_printer();
        }
    }
    ~ScopedFilamentPrinter() {
        size_t i = 0;
        for (auto* m : sensors::sensor_managers()) {
            m->forget_printer();
            m->set_sync_mode(was_sync[i++]);
        }
    }
    std::vector<bool> was_sync;
};

/// Saved settings: role @p role on each of @p names.
void seed_roles(const std::vector<std::pair<std::string, std::string>>& name_roles) {
    json sensors = json::array();
    for (const auto& [name, role] : name_roles) {
        sensors.push_back(
            {{"klipper_name", name}, {"role", role}, {"enabled", true}, {"type", "switch"}});
    }
    Config* global = Config::get_instance();
    global->get_json(global->df() + "filament_sensors") = {{"sensors", sensors}};
}

uint8_t role_of(const std::string& name) {
    sensors::SensorEntry entry;
    REQUIRE(FilamentSensorManager::instance().find(name, entry));
    return entry.role;
}

bool missing_holds(const std::string& name, FilamentSensorRole role) {
    for (const auto& holder : FilamentSensorManager::instance().missing_role_holders()) {
        if (holder.klipper_name == name) {
            return holder.role == static_cast<uint8_t>(role);
        }
    }
    return false;
}

size_t role_warnings(const helix::test::ScopedNoticeCapture& notices) {
    return static_cast<size_t>(
        std::count_if(notices.all().begin(), notices.all().end(), [](const Notice& n) {
            return n.severity == NoticeSeverity::WARNING &&
                   n.message.find("extruder_sensor") != std::string::npos;
        }));
}

} // namespace

TEST_CASE_METHOD(ValidatorFixture,
                 "A role on a sensor discovery does not list is told once each time it goes",
                 "[hardware][validator][missing_role]") {
    ScopedFilamentPrinter scoped;
    seed_roles({{kGoneSensor, "runout"}, {kLiveSensor, "none"}});
    helix::test::ScopedNoticeCapture notices;
    HardwareValidator validator;
    const auto pass = [&] {
        auto result = validator.validate(&config, client.hardware());
        validator.notify_user(result);
        return result;
    };

    // Settings loaded, discovery not yet: nothing says what is present.
    FilamentSensorManager::instance().load_settings();
    CHECK(FilamentSensorManager::instance().missing_role_holders().empty());
    pass();
    CHECK(role_warnings(notices) == 0);

    discover_filament_sensors(client, {kLiveSensor});
    // Also a Hardware Health row: the role notice tells it, the count of others does not.
    HardwareValidator::set_inventory_state(&config, kGoneSensor, Stored::Acknowledged);
    pass();
    REQUIRE(role_warnings(notices) == 1);
    CHECK(std::count_if(notices.all().begin(), notices.all().end(), [](const Notice& n) {
              return n.severity == NoticeSeverity::WARNING;
          }) == 1);
    const auto it = std::find_if(notices.all().begin(), notices.all().end(), [](const Notice& n) {
        return n.message.find("extruder_sensor") != std::string::npos;
    });
    CHECK(it->message == "Runout sensor not found: extruder_sensor");
    CHECK(it->action != nullptr);

    // A reconnect with the same sensors repeats nothing.
    discover_filament_sensors(client, {kLiveSensor});
    pass();
    CHECK(role_warnings(notices) == 1);

    // Back after a Klipper restart: the role works again and nothing is missing.
    discover_filament_sensors(client, {kLiveSensor, kGoneSensor});
    CHECK(pass().missing_sensor_roles.empty());
    CHECK(role_warnings(notices) == 1);
    CHECK(role_of(kGoneSensor) == static_cast<uint8_t>(FilamentSensorRole::RUNOUT));

    // Gone again in the same boot: news again.
    discover_filament_sensors(client, {kLiveSensor});
    pass();
    CHECK(role_warnings(notices) == 2);
}

TEST_CASE_METHOD(ValidatorFixture, "A saved role on a missing sensor survives a save until moved",
                 "[hardware][validator][missing_role]") {
    ScopedFilamentPrinter scoped;
    seed_roles({{kGoneSensor, "runout"}, {kLiveSensor, "none"}});
    discover_filament_sensors(client, {kLiveSensor});
    auto& fsm = FilamentSensorManager::instance();
    const auto runout = static_cast<uint8_t>(FilamentSensorRole::RUNOUT);

    // Any save (another sensor's toggle) keeps the user's choice.
    fsm.set_enabled(kLiveSensor, false);
    fsm.save_settings();
    fsm.load_settings();
    auto missing = fsm.missing_role_holders();
    REQUIRE(missing.size() == 1);
    CHECK(missing[0].klipper_name == kGoneSensor);
    CHECK(missing[0].role == runout);

    // Shown on the sensors page after the discovered rows: not found, role still set.
    const auto row = fsm.row(fsm.sensor_count());
    CHECK(row.klipper_name == kGoneSensor);
    CHECK(row.name == "extruder_sensor");
    CHECK(row.alert);
    CHECK(row.state == "Not found");
    const auto offered = fsm.offered_roles();
    const auto at = std::find(offered.begin(), offered.end(), runout);
    REQUIRE(at != offered.end());
    CHECK(row.selected_role == static_cast<int>(at - offered.begin()));

    // Giving runout to the live sensor moves it: the missing holder is dropped.
    fsm.set_role(kLiveSensor, runout);
    fsm.save_settings();
    fsm.load_settings();
    CHECK(fsm.missing_role_holders().empty());
    helix::test::ScopedNoticeCapture notices;
    HardwareValidator validator;
    validator.notify_user(validator.validate(&config, client.hardware()));
    CHECK(role_warnings(notices) == 0);
}

TEST_CASE_METHOD(ValidatorFixture, "A role picked on a missing holder takes it from no live one",
                 "[hardware][validator][missing_role]") {
    ScopedFilamentPrinter scoped;
    const bool per_lane = GENERATE(true, false);
    CAPTURE(per_lane);
    // Per lane, e3 held RUNOUT when it was last seen, as each live lane does.
    const std::vector<std::string> live =
        per_lane ? std::vector<std::string>{"filament_switch_sensor e0_filament",
                                            "filament_switch_sensor e1_filament",
                                            "filament_switch_sensor e2_filament"}
                 : std::vector<std::string>{kLiveSensor};
    const std::string gone = per_lane ? "filament_switch_sensor e3_filament" : kGoneSensor;
    std::vector<std::pair<std::string, std::string>> saved;
    for (const auto& name : live) {
        saved.emplace_back(name, "runout");
    }
    saved.emplace_back(gone, per_lane ? "runout" : "toolhead");
    seed_roles(saved);
    discover_filament_sensors(client, live);

    auto& fsm = FilamentSensorManager::instance();
    const auto runout = static_cast<uint8_t>(FilamentSensorRole::RUNOUT);
    fsm.set_role(gone, static_cast<uint8_t>(FilamentSensorRole::TOOLHEAD));
    fsm.set_role(gone, runout);
    for (const auto& name : live) {
        INFO(name);
        CHECK(role_of(name) == runout);
    }
    CHECK(missing_holds(gone, FilamentSensorRole::RUNOUT));

    if (per_lane) {
        // Giving RUNOUT to a live lane keeps the other lane's missing holder.
        fsm.set_role(live[0], runout);
        CHECK(missing_holds(gone, FilamentSensorRole::RUNOUT));
        CHECK(role_of(live[1]) == runout);
    }

    // None drops the missing holder and nothing else.
    fsm.set_role(gone, 0);
    CHECK(fsm.missing_role_holders().empty());
    CHECK(role_of(live[0]) == runout);
}

TEST_CASE_METHOD(ValidatorFixture, "A missing role on a filament system's own sensor is not told",
                 "[hardware][validator][missing_role]") {
    ScopedFilamentPrinter scoped;
    const std::string owned = "filament_switch_sensor extruder_tool_start";
    seed_roles({{owned, "runout"}, {kGoneSensor, "toolhead"}});
    client.set_additional_objects({"AFC", "AFC_extruder extruder"});
    discover_filament_sensors(client, {kLiveSensor});
    REQUIRE(client.hardware().mmu_type() == AmsType::AFC);

    helix::test::ScopedNoticeCapture notices;
    HardwareValidator validator;
    const auto result = validator.validate(&config, client.hardware());
    REQUIRE(result.missing_sensor_roles.size() == 1);
    CHECK(result.missing_sensor_roles[0].klipper_name == kGoneSensor);
}

TEST_CASE_METHOD(ValidatorFixture, "A CANVAS replaces the stock runout sensor, others do not",
                 "[hardware][validator][missing_role]") {
    ScopedFilamentPrinter scoped;
    const std::string stock = GENERATE("filament_switch_sensor filament_sensor",
                                       "filament_motion_sensor filament_motion");
    seed_roles({{stock, "runout"}});
    // Reported before the CANVAS was fitted, or carried over by a settings migration.
    HardwareValidator::set_inventory_state(&config, stock, Stored::Seen);
    const bool canvas = GENERATE(true, false);
    CAPTURE(stock, canvas);
    client.set_additional_objects({"AFC", canvas ? "AFC_canvas CANVAS" : "AFC_BoxTurtle Turtle_1"});
    discover_filament_sensors(client, {});
    REQUIRE(client.hardware().mmu_type() == AmsType::AFC);

    helix::test::ScopedNoticeCapture notices;
    HardwareValidator validator;
    const auto result = validator.validate(&config, client.hardware());
    CHECK(result.missing_sensor_roles.empty() == canvas);
    const bool listed =
        std::any_of(result.expected_missing.begin(), result.expected_missing.end(),
                    [&](const HardwareIssue& issue) { return issue.hardware_name == stock; });
    CHECK(listed != canvas);
}

// The hardware validation subjects: what a verdict publishes to the Settings panel.

namespace {

int json_number(const char* subject) {
    return lv_subject_get_int(lv_xml_get_subject(nullptr, subject));
}

std::string text(const char* subject) {
    return lv_subject_get_string(lv_xml_get_subject(nullptr, subject));
}

HardwareValidationResult verdict(int critical, int missing, int fresh) {
    HardwareValidationResult r;
    for (int i = 0; i < critical; ++i) {
        r.critical_missing.push_back(
            HardwareIssue::critical("heater" + std::to_string(i), HardwareType::HEATER, "Missing"));
    }
    for (int i = 0; i < missing; ++i) {
        r.expected_missing.push_back(
            HardwareIssue::warning("sensor" + std::to_string(i), HardwareType::SENSOR, "Missing"));
    }
    for (int i = 0; i < fresh; ++i) {
        r.newly_discovered.push_back(
            HardwareIssue::info("fan" + std::to_string(i), HardwareType::FAN, "New"));
    }
    return r;
}

} // namespace

TEST_CASE_METHOD(FreshRegisteredPrinterState,
                 "a hardware verdict publishes its counts, badge and wording",
                 "[characterization][hardware-validation]") {
    constexpr int kInfo = static_cast<int>(HardwareStatusLevel::INFO);
    const struct {
        int critical, missing, fresh, level;
        const char *title, *detail, *label;
    } rows[] = {
        {0, 0, 0, 0, "All Healthy", "All configured hardware detected", "No Hardware Issues"},
        {2, 0, 0, 2, "2 Issues Detected", "2 critical", "2 Hardware Issues"},
        {0, 1, 0, 1, "1 Issue Detected", "1 missing", "1 Hardware Issue"},
        // New hardware is no issue: the headline counts it as new items.
        {0, 0, 3, kInfo, "3 new items", "Nothing is missing", "3 new items"},
        {1, 2, 1, 2, "4 Issues Detected", "1 critical, 2 missing, 1 new", "4 Hardware Issues"},
        {1, 0, 1, 2, "2 Issues Detected", "1 critical, 1 new", "2 Hardware Issues"},
    };
    auto& validation = state.hardware_validation_state();
    for (const auto& row : rows) {
        INFO(row.critical << " critical, " << row.missing << " missing, " << row.fresh << " new");
        validation.set_hardware_validation_result(verdict(row.critical, row.missing, row.fresh));
        CHECK(json_number("hardware_critical_count") == row.critical);
        CHECK(json_number("hardware_warning_count") == row.missing);
        CHECK(json_number("hardware_info_count") == row.fresh);
        CHECK(json_number("hardware_status_level") == row.level);
        CHECK(text("hardware_status_title") == row.title);
        CHECK(text("hardware_status_detail") == row.detail);
        CHECK(text("hardware_issues_label") == row.label);
        CHECK(validation.has_hardware_issues() == (row.critical + row.missing + row.fresh > 0));
        CHECK(validation.get_hardware_validation_result().expected_missing.size() ==
              static_cast<size_t>(row.missing));
    }
}

TEST_CASE_METHOD(FreshRegisteredPrinterState, "a new hardware verdict repaints both status labels",
                 "[characterization][hardware-validation]") {
    SubjectNotifications title(lv_xml_get_subject(nullptr, "hardware_status_title"));
    SubjectNotifications detail(lv_xml_get_subject(nullptr, "hardware_status_detail"));
    state.hardware_validation_state().set_hardware_validation_result(verdict(1, 0, 0));
    CHECK(title.count == 1);
    CHECK(detail.count == 1);
}

// TDD tests for registry-driven role validation in HardwareValidator.
//
// Production flow: fan and heater roles are resolved+persisted to config (pre-heal)
// by FanRoleConfig::from_config and the heater heal block in the discovery sequence,
// BEFORE HardwareValidator::validate() runs. When a pre-heal fires, validate() sees
// Tier 0 Resolved and stays silent. A role naming hardware the inventory has seen
// and discovery no longer reports surfaces as expected_missing.
//
// Populate pattern: MoonrakerClientMock::set_fans/set_heaters + client.hardware()
// Config pattern:   local Config with v3 format via setup_printer_data()

// Local test fixture (separate name from helix::HardwareValidatorConfigFixture
// in test_hardware_validator.cpp to avoid ODR collision)
namespace helix {
class RoleValidatorFixture {
  protected:
    Config config;
    MoonrakerClientMock client;

    void setup_printer_data(const json& printer_data) {
        helix::setup_printer_data(config, printer_data);
    }

    void setup_minimal(const json& fans_node = json::object(),
                       const json& heaters_node = json::object(),
                       const json& ignored_list = json::array()) {
        json inventory = json::object();
        for (const auto& name : ignored_list) {
            inventory[name.get<std::string>()] = "ignored";
        }
        json printer = {{"moonraker_host", "127.0.0.1"},
                        {"moonraker_port", 7125},
                        {"hardware", {{"inventory", inventory}}}};
        if (!fans_node.empty())
            printer["fans"] = fans_node;
        if (!heaters_node.empty())
            printer["heaters"] = heaters_node;
        setup_printer_data(printer);
    }
};
} // namespace helix

// load_seen_hardware: every fan and heater the inventory has an entry for

TEST_CASE_METHOD(helix::RoleValidatorFixture,
                 "load_seen_hardware reads the fans and heaters of the inventory",
                 "[hwvalidate][roles][2044]") {
    setup_minimal();
    config.set<json>(config.df() + "hardware/inventory", {{"extruder", "seen"},
                                                          {"heater_bed", "acknowledged"},
                                                          {"fan", "seen"},
                                                          {"fan_generic chamber", "new"},
                                                          {"neopixel lights", "acknowledged"}});

    const helix::SeenHardware seen = HardwareValidator::load_seen_hardware(&config);

    const std::vector<std::string> fans = {"fan", "fan_generic chamber"};
    const std::vector<std::string> heaters = {"extruder", "heater_bed"};
    CHECK(seen.fans == fans);
    CHECK(seen.heaters == heaters);
}

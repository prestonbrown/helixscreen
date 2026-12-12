// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_hardware_validator.cpp
 * @brief HardwareValidator over the hardware inventory: what is new, what is not
 *        found, and the notices each earns
 */

#include "../test_helpers/config_test_access.h"
#include "../test_helpers/notice_capture.h"
#include "../test_helpers/sensor_manager_test_access.h"
#include "config.h"
#include "filament_sensor_manager.h"
#include "filament_sensor_types.h"
#include "hardware_inventory.h"
#include "hardware_validator.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"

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
}

TEST_CASE_METHOD(ValidatorFixture, "Answering a new item takes it off the new list",
                 "[hardware][validator]") {
    client.set_fans({"fan", "fan_generic bed_fans"});
    REQUIRE(lists(connect().newly_discovered, "fan_generic bed_fans"));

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

TEST_CASE_METHOD(ValidatorFixture, "Missing role hardware warns until its role is re-pointed",
                 "[hardware][validator]") {
    client.set_fans({"fan", "heater_fan hotend_fan", "heater_fan other"});
    printer({{"fans", {{"part", "fan"}, {"hotend", "heater_fan hotend_fan"}}}});
    connect();
    REQUIRE(stored("heater_fan hotend_fan") == Stored::Seen);

    client.set_fans({"fan", "heater_fan other"});
    CHECK(lists(connect().expected_missing, "heater_fan hotend_fan"));

    config.set<std::string>(config.df() + "fans/hotend", "heater_fan other");
    CHECK_FALSE(lists(connect().expected_missing, "heater_fan hotend_fan"));
}

TEST_CASE_METHOD(ValidatorFixture, "A saved filament sensor that disappeared is flagged",
                 "[hardware][validator]") {
    seed_saved_filament_sensors("filament_switch_sensor runout");
    client.set_filament_sensors({"filament_switch_sensor runout"});
    connect();
    client.set_filament_sensors({});
    CHECK(lists(connect().expected_missing, "filament_switch_sensor runout"));
}

TEST_CASE_METHOD(ValidatorFixture, "A missing extruder is critical unless ignored",
                 "[hardware][validator]") {
    client.set_heaters({"heater_bed"});
    REQUIRE(connect().has_critical());
    HardwareValidator::set_inventory_state(&config, "extruder", Stored::Ignored);
    CHECK_FALSE(connect().has_critical());
}

TEST_CASE("kinematics none skips the extruder check", "[hardware][validator]") {
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"heater_bed"}));
    hw.parse_config_keys(json{{"printer", {{"kinematics", "none"}}}});
    HardwareValidator validator;
    CHECK_FALSE(validator.validate(nullptr, hw).has_critical());
}

TEST_CASE_METHOD(ValidatorFixture, "A filament system's own sensors are never new",
                 "[hardware][validator]") {
    client.set_additional_objects({"AFC"});
    client.set_filament_sensors(
        {"filament_switch_sensor tool_start", "filament_switch_sensor tool_end"});
    REQUIRE(client.hardware().mmu_type() == AmsType::AFC);
    const auto result = connect();
    CHECK_FALSE(lists(result.newly_discovered, "filament_switch_sensor tool_start"));
    CHECK_FALSE(lists(result.newly_discovered, "filament_switch_sensor tool_end"));
}

TEST_CASE_METHOD(ValidatorFixture, "A filament system's own sensors are never reported missing",
                 "[hardware][validator]") {
    const std::vector<std::string> owned = {
        "filament_switch_sensor Ace2_1_hub_Hub", "filament_switch_sensor virtual_bypass",
        "filament_switch_sensor quiet_mode", "filament_switch_sensor extruder_tool_start"};
    const std::string gone = "filament_switch_sensor toolhead_sensor";

    inventory::Inventory seeded;
    for (const auto& name : owned) {
        seeded.set(name, Stored::Acknowledged);
    }
    seeded.set(gone, Stored::Acknowledged);
    seeded.store(config);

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

TEST_CASE_METHOD(ValidatorFixture, "A missing extruder is announced once per boot",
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
}

TEST_CASE_METHOD(ValidatorFixture, "A pass that shows no notice spends no warning",
                 "[hardware][validator]") {
    client.set_leds({"neopixel lights"});
    connect();
    HardwareValidator::set_inventory_state(&config, "neopixel lights", Stored::Acknowledged);
    client.set_leds({});

    // Setup is running: the discovery validates but shows nothing.
    REQUIRE(lists(HardwareValidator().validate(&config, client.hardware()).expected_missing,
                  "neopixel lights"));
    size_t count = 0;
    connect(&count);
    CHECK(count == 1);
}

// ============================================================================
// A sensor role held by a sensor discovery no longer lists
// ============================================================================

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

/// Saved settings: the runout role on @p runout, every other name with none.
void seed_runout_role(const std::string& runout, const std::vector<std::string>& others) {
    json sensors = json::array(
        {{{"klipper_name", runout}, {"role", "runout"}, {"enabled", true}, {"type", "switch"}}});
    for (const auto& name : others) {
        sensors.push_back(
            {{"klipper_name", name}, {"role", "none"}, {"enabled", true}, {"type", "switch"}});
    }
    Config* global = Config::get_instance();
    global->get_json(global->df() + "filament_sensors") = {{"sensors", sensors}};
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
                 "A role on a sensor discovery does not list is told once, naming role and sensor",
                 "[hardware][validator][missing_role]") {
    ScopedFilamentPrinter scoped;
    seed_runout_role(kGoneSensor, {kLiveSensor});
    discover_filament_sensors(client, {kLiveSensor});
    // Also a Hardware Health row: the role notice tells it, the count of others does not.
    HardwareValidator::set_inventory_state(&config, kGoneSensor, Stored::Acknowledged);

    helix::test::ScopedNoticeCapture notices;
    HardwareValidator validator;
    validator.notify_user(validator.validate(&config, client.hardware()));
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
    validator.notify_user(validator.validate(&config, client.hardware()));
    CHECK(role_warnings(notices) == 1);
}

TEST_CASE_METHOD(ValidatorFixture, "A missing sensor role is not told before discovery has run",
                 "[hardware][validator][missing_role]") {
    ScopedFilamentPrinter scoped;
    seed_runout_role(kGoneSensor, {kLiveSensor});
    // Settings loaded, discovery not yet: nothing says what is present.
    FilamentSensorManager::instance().load_settings();
    CHECK(FilamentSensorManager::instance().missing_role_holders().empty());

    helix::test::ScopedNoticeCapture notices;
    HardwareValidator validator;
    validator.notify_user(validator.validate(&config, client.hardware()));
    CHECK(role_warnings(notices) == 0);
}

TEST_CASE_METHOD(ValidatorFixture, "A sensor role whose sensor comes back clears, and warns again",
                 "[hardware][validator][missing_role]") {
    ScopedFilamentPrinter scoped;
    seed_runout_role(kGoneSensor, {kLiveSensor});
    helix::test::ScopedNoticeCapture notices;
    HardwareValidator validator;

    discover_filament_sensors(client, {kLiveSensor});
    validator.notify_user(validator.validate(&config, client.hardware()));
    REQUIRE(role_warnings(notices) == 1);

    // Back after a Klipper restart: the role works again and nothing is missing.
    discover_filament_sensors(client, {kLiveSensor, kGoneSensor});
    const auto back = validator.validate(&config, client.hardware());
    CHECK(back.missing_sensor_roles.empty());
    validator.notify_user(back);
    CHECK(role_warnings(notices) == 1);
    sensors::SensorEntry entry;
    REQUIRE(FilamentSensorManager::instance().find(kGoneSensor, entry));
    CHECK(entry.role == static_cast<uint8_t>(FilamentSensorRole::RUNOUT));

    // Gone again in the same boot: news again.
    discover_filament_sensors(client, {kLiveSensor});
    validator.notify_user(validator.validate(&config, client.hardware()));
    CHECK(role_warnings(notices) == 2);
}

TEST_CASE_METHOD(ValidatorFixture, "A saved role on a missing sensor survives a save until moved",
                 "[hardware][validator][missing_role]") {
    ScopedFilamentPrinter scoped;
    seed_runout_role(kGoneSensor, {kLiveSensor});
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

TEST_CASE_METHOD(ValidatorFixture,
                 "A role picked on a missing per-lane holder takes RUNOUT from no live lane",
                 "[hardware][validator][missing_role]") {
    ScopedFilamentPrinter scoped;
    const std::vector<std::string> live = {"filament_switch_sensor e0_filament",
                                           "filament_switch_sensor e1_filament",
                                           "filament_switch_sensor e2_filament"};
    const std::string gone = "filament_switch_sensor e3_filament";
    // e3 held RUNOUT when it was last seen, as each live lane does.
    seed_roles({{live[0], "runout"}, {live[1], "runout"}, {live[2], "runout"}, {gone, "runout"}});
    discover_filament_sensors(client, live);
    REQUIRE(missing_holds(gone, FilamentSensorRole::RUNOUT));

    auto& fsm = FilamentSensorManager::instance();
    const auto runout = static_cast<uint8_t>(FilamentSensorRole::RUNOUT);
    fsm.set_role(gone, static_cast<uint8_t>(FilamentSensorRole::TOOLHEAD));
    fsm.set_role(gone, runout);
    for (const auto& name : live) {
        INFO(name);
        CHECK(role_of(name) == runout);
    }
    CHECK(missing_holds(gone, FilamentSensorRole::RUNOUT));

    // Giving RUNOUT to a live lane keeps the other lane's missing holder.
    fsm.set_role(live[0], runout);
    CHECK(missing_holds(gone, FilamentSensorRole::RUNOUT));
    CHECK(role_of(live[1]) == runout);
}

TEST_CASE_METHOD(ValidatorFixture,
                 "A role picked on a missing holder leaves the live holder its role",
                 "[hardware][validator][missing_role]") {
    ScopedFilamentPrinter scoped;
    seed_roles({{kLiveSensor, "runout"}, {kGoneSensor, "toolhead"}});
    discover_filament_sensors(client, {kLiveSensor});
    auto& fsm = FilamentSensorManager::instance();
    const auto runout = static_cast<uint8_t>(FilamentSensorRole::RUNOUT);
    REQUIRE(role_of(kLiveSensor) == runout);

    fsm.set_role(kGoneSensor, runout);
    CHECK(role_of(kLiveSensor) == runout);
    CHECK(missing_holds(kGoneSensor, FilamentSensorRole::RUNOUT));

    // None drops the missing holder and nothing else.
    fsm.set_role(kGoneSensor, 0);
    CHECK(fsm.missing_role_holders().empty());
    CHECK(role_of(kLiveSensor) == runout);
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

// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/filament_sensor_manager_test_access.h"
#include "../test_helpers/golden_json.h"
#include "../ui_test_utils.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "filament_sensor_types.h"
#include "printer_discovery.h"

#include <chrono>
#include <fstream>
#include <future>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;

using namespace helix;

// Test Fixture

class FilamentSensorTestFixture : public LVGLTestFixture {
  public:
    FilamentSensorTestFixture() {
        // Reset state for test isolation first (clears subjects)
        FilamentSensorManagerTestAccess::reset(mgr());

        // Initialize subjects after reset
        mgr().init_subjects();
    }

    ~FilamentSensorTestFixture() {
        // Reset after each test
        FilamentSensorManagerTestAccess::reset(mgr());
    }

  protected:
    FilamentSensorManager& mgr() {
        return FilamentSensorManager::instance();
    }

    // Helper to discover standard test sensors
    void discover_test_sensors() {
        std::vector<std::string> sensors = {"filament_switch_sensor runout",
                                            "filament_switch_sensor toolhead",
                                            "filament_motion_sensor encoder"};
        discover_filament_sensors(mgr(), sensors);
        FilamentSensorManagerTestAccess::clear_startup_grace_period(mgr());
    }

    // Helper to simulate Moonraker status update
    void update_sensor_state(const std::string& klipper_name, bool detected) {
        json status;
        status[klipper_name]["filament_detected"] = detected;
        mgr().update_from_status(status);
    }
};

// The role and type names are what settings.json stores.
TEST_CASE("FilamentSensorTypes - saved role and type names round-trip", "[filament][types]") {
    const std::pair<FilamentSensorRole, std::string> roles[] = {
        {FilamentSensorRole::NONE, "none"},
        {FilamentSensorRole::RUNOUT, "runout"},
        {FilamentSensorRole::TOOLHEAD, "toolhead"},
        {FilamentSensorRole::ENTRY, "entry"},
    };
    for (const auto& [role, name] : roles) {
        INFO(name);
        CHECK(role_to_config_string(role) == name);
        CHECK(role_from_config_string(name) == role);
    }
    const std::pair<FilamentSensorType, std::string> types[] = {
        {FilamentSensorType::SWITCH, "switch"},
        {FilamentSensorType::MOTION, "motion"},
    };
    for (const auto& [type, name] : types) {
        INFO(name);
        CHECK(type_to_config_string(type) == name);
        CHECK(type_from_config_string(name) == type);
    }
    // A filament sensor is never a Z probe, so a saved "z_probe" reads as unassigned.
    CHECK(role_from_config_string("z_probe") == FilamentSensorRole::NONE);
    CHECK(role_from_config_string("") == FilamentSensorRole::NONE);
    CHECK(type_from_config_string("") == FilamentSensorType::SWITCH);
}

TEST_CASE_METHOD(FilamentSensorTestFixture, "FilamentSensorManager - discovery",
                 "[filament][discovery]") {
    constexpr auto kSwitch = FilamentSensorType::SWITCH;
    constexpr auto kMotion = FilamentSensorType::MOTION;
    struct Row {
        const char* what;
        std::vector<std::string> objects;
        std::vector<std::pair<std::string, FilamentSensorType>> found;
    };
    const Row rows[] = {
        {"a switch sensor", {"filament_switch_sensor fsensor"}, {{"fsensor", kSwitch}}},
        {"a motion sensor", {"filament_motion_sensor encoder"}, {{"encoder", kMotion}}},
        {"several, in order",
         {"filament_switch_sensor runout", "filament_switch_sensor toolhead",
          "filament_motion_sensor encoder"},
         {{"runout", kSwitch}, {"toolhead", kSwitch}, {"encoder", kMotion}}},
        {"other objects and a bare prefix are ignored",
         {"filament_switch_sensor valid", "invalid_sensor_name", "filament_switch_sensor",
          "temperature_sensor chamber"},
         {{"valid", kSwitch}}},
        {"an empty list", {}, {}},
    };
    REQUIRE(lv_subject_get_int(mgr().count_subject()) == 0);
    for (const Row& r : rows) {
        INFO(r.what);
        discover_test_sensors(); // each list replaces what was there
        discover_filament_sensors(mgr(), r.objects);

        const auto configs = mgr().get_sensors();
        REQUIRE(configs.size() == r.found.size());
        CHECK(mgr().sensor_count() == r.found.size());
        CHECK(lv_subject_get_int(mgr().count_subject()) == static_cast<int>(r.found.size()));
        for (size_t i = 0; i < configs.size(); i++) {
            CHECK(configs[i].sensor_name == r.found[i].first);
            CHECK(configs[i].type == r.found[i].second);
            CHECK(configs[i].enabled);
        }
    }

    discover_filament_sensors(mgr(), {"filament_switch_sensor fsensor"});
    CHECK(mgr().get_sensors()[0].klipper_name == "filament_switch_sensor fsensor");
    CHECK(mgr().get_sensors()[0].role == FilamentSensorRole::NONE);
}

TEST_CASE_METHOD(FilamentSensorTestFixture, "FilamentSensorManager - role assignment",
                 "[filament][roles]") {
    using Role = FilamentSensorRole;
    discover_test_sensors();
    auto assign = [&](const char* name, Role role) {
        mgr().set_role(std::string("filament_switch_sensor ") + name, static_cast<uint8_t>(role));
    };
    // runout, toolhead, encoder
    auto roles = [&] {
        std::vector<Role> out;
        for (const auto& config : mgr().get_sensors())
            out.push_back(config.role);
        return out;
    };

    assign("runout", Role::RUNOUT);
    CHECK(roles() == std::vector<Role>{Role::RUNOUT, Role::NONE, Role::NONE});
    // A role moves: it leaves its previous holder.
    assign("toolhead", Role::RUNOUT);
    CHECK(roles() == std::vector<Role>{Role::NONE, Role::RUNOUT, Role::NONE});
    assign("runout", Role::TOOLHEAD);
    assign("toolhead", Role::NONE);
    CHECK(roles() == std::vector<Role>{Role::TOOLHEAD, Role::NONE, Role::NONE});
    // An unknown name takes nothing from the holder.
    assign("nonexistent", Role::TOOLHEAD);
    CHECK(roles() == std::vector<Role>{Role::TOOLHEAD, Role::NONE, Role::NONE});
}

TEST_CASE_METHOD(FilamentSensorTestFixture, "FilamentSensorManager - enable/disable",
                 "[filament][enable]") {
    discover_test_sensors();
    lv_subject_t* master = FilamentSensorManagerTestAccess::master_enabled_subject(mgr());
    REQUIRE(mgr().is_master_enabled());
    REQUIRE(lv_subject_get_int(master) == 1);

    mgr().set_enabled("filament_switch_sensor runout", false);
    for (const auto& config : mgr().get_sensors()) {
        INFO(config.sensor_name);
        CHECK(config.enabled == (config.sensor_name != "runout"));
    }

    mgr().set_master_enabled(false);
    CHECK_FALSE(mgr().is_master_enabled());
    CHECK(lv_subject_get_int(master) == 0);
    mgr().set_master_enabled(true);
    CHECK(mgr().is_master_enabled());
    CHECK(lv_subject_get_int(master) == 1);
}

TEST_CASE_METHOD(FilamentSensorTestFixture, "FilamentSensorManager - state updates",
                 "[filament][state]") {
    discover_test_sensors();
    mgr().set_role("filament_switch_sensor runout",
                   static_cast<uint8_t>(FilamentSensorRole::RUNOUT));
    auto reading = [&](FilamentSensorRole role) {
        return FilamentSensorManagerTestAccess::role_state(mgr(), role);
    };
    int fired = 0;
    std::string changed;
    bool was = false;
    bool is = true;
    mgr().set_state_change_callback([&](const std::string& name,
                                        const FilamentSensorState& old_state,
                                        const FilamentSensorState& new_state) {
        fired++;
        changed = name;
        was = old_state.filament_detected;
        is = new_state.filament_detected;
    });

    // Present until a status frame says otherwise: never a false runout.
    REQUIRE(reading(FilamentSensorRole::RUNOUT)->filament_detected);
    update_sensor_state("filament_switch_sensor runout", false);
    CHECK_FALSE(reading(FilamentSensorRole::RUNOUT)->filament_detected);
    CHECK(fired == 1);
    CHECK(changed == "filament_switch_sensor runout");
    CHECK(was);
    CHECK_FALSE(is);

    update_sensor_state("filament_switch_sensor runout", false);
    CHECK(fired == 1);

    mgr().set_role("filament_motion_sensor encoder",
                   static_cast<uint8_t>(FilamentSensorRole::ENTRY));
    mgr().update_from_status(
        json{{"filament_motion_sensor encoder",
              {{"filament_detected", true}, {"enabled", true}, {"detection_count", 42}}}});
    REQUIRE(reading(FilamentSensorRole::ENTRY));
    CHECK(reading(FilamentSensorRole::ENTRY)->detection_count == 42);
}

// Icon value: -1 no sensor, 0 empty, 1 loaded, 2 disabled. A disabled sensor is
// shown muted: a hidden icon would read as "all fine".
TEST_CASE_METHOD(FilamentSensorTestFixture,
                 "FilamentSensorManager - what a role reads, by assignment and switches",
                 "[filament][queries][subjects]") {
    struct Row {
        const char* what;
        bool assigned, present, sensor_on, master_on;
        bool detected, available, runout;
        int icon;
    };
    const Row rows[] = {
        {"loaded", true, true, true, true, true, true, false, 1},
        {"empty", true, false, true, true, false, true, true, 0},
        {"sensor off", true, true, false, true, false, false, false, 2},
        {"master off", true, false, true, false, false, false, false, 2},
        {"unassigned", false, false, true, true, false, false, false, -1},
    };
    const auto role = FilamentSensorRole::RUNOUT;
    for (const Row& r : rows) {
        INFO(r.what);
        FilamentSensorManagerTestAccess::reset(mgr());
        mgr().init_subjects();
        discover_test_sensors(); // "runout" takes RUNOUT by name
        if (!r.assigned)
            mgr().set_role("filament_switch_sensor runout",
                           static_cast<uint8_t>(FilamentSensorRole::NONE));
        update_sensor_state("filament_switch_sensor runout", r.present);
        mgr().set_enabled("filament_switch_sensor runout", r.sensor_on);
        mgr().set_master_enabled(r.master_on);

        CHECK(mgr().is_filament_detected(role) == r.detected);
        CHECK(mgr().is_sensor_available(role) == r.available);
        CHECK_FALSE(mgr().is_filament_detected(FilamentSensorRole::TOOLHEAD));
        CHECK_FALSE(mgr().is_filament_detected(FilamentSensorRole::NONE));
        CHECK(FilamentSensorManagerTestAccess::role_state(mgr(), role).has_value() == r.assigned);
        CHECK(mgr().has_any_runout() == r.runout);
        CHECK(lv_subject_get_int(mgr().get_any_runout_subject()) == (r.runout ? 1 : 0));
        CHECK(lv_subject_get_int(mgr().get_runout_detected_subject()) == r.icon);
        CHECK(lv_subject_get_int(mgr().get_toolhead_detected_subject()) == -1);
        CHECK(lv_subject_get_int(mgr().get_entry_detected_subject()) == -1);
    }
}

TEST_CASE_METHOD(FilamentSensorTestFixture, "FilamentSensorManager - edge cases",
                 "[filament][edge]") {
    discover_filament_sensors(mgr(), {"filament_switch_sensor my runout sensor"});
    REQUIRE(mgr().sensor_count() == 1);
    CHECK(mgr().get_sensors()[0].sensor_name == "my runout sensor");

    // A frame for a sensor nobody discovered, and an empty one, change nothing.
    update_sensor_state("filament_switch_sensor unknown", false);
    mgr().update_from_status(json::object());
    CHECK(mgr().sensor_count() == 1);
}

// Saved Settings

namespace {

json& filament_settings_slot() {
    return Config::get_instance()->get_json(Config::get_instance()->df() + "filament_sensors");
}

const FilamentSensorConfig* find_config(const std::vector<FilamentSensorConfig>& configs,
                                        const std::string& klipper_name) {
    for (const auto& c : configs) {
        if (c.klipper_name == klipper_name) {
            return &c;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(FilamentSensorTestFixture, "FilamentSensorManager - saved config reads back",
                 "[filament][sensors]") {
    std::ifstream in(helix::test::golden_path("sensor_settings", "filament"));
    REQUIRE(in.good());
    const json fixture = json::parse(in, nullptr, false);
    REQUIRE_FALSE(fixture.is_discarded());

    std::vector<std::string> objects;
    for (const auto& sensor : fixture["sensors"]) {
        objects.push_back(sensor["klipper_name"].get<std::string>());
    }
    discover_filament_sensors(mgr(), objects);
    const json previous = filament_settings_slot();
    filament_settings_slot() = fixture;
    mgr().set_master_enabled(false);
    mgr().load_settings();

    const auto configs = mgr().get_sensors();
    REQUIRE(configs.size() == objects.size());
    CHECK(find_config(configs, "filament_switch_sensor tool_start")->role ==
          FilamentSensorRole::RUNOUT);
    CHECK(find_config(configs, "filament_switch_sensor tool_end")->role ==
          FilamentSensorRole::NONE);
    CHECK(find_config(configs, "filament_switch_sensor lane2_load")->lane == 1);
    CHECK(find_config(configs, "filament_switch_sensor lane1_load")->lane == -1);
    CHECK(mgr().is_master_enabled());

    filament_settings_slot() = json::object();
    mgr().save_settings();
    CHECK(filament_settings_slot().dump() == fixture.dump());
    filament_settings_slot() = previous;
}

TEST_CASE_METHOD(FilamentSensorTestFixture,
                 "FilamentSensorManager - a wrong-typed saved field is skipped, not fatal",
                 "[filament][sensors]") {
    discover_test_sensors(); // "runout" takes RUNOUT by name
    const json previous = filament_settings_slot();
    filament_settings_slot() =
        json{{"master_enabled", "no"},
             {"sensors", json::array({
                             {{"klipper_name", "filament_switch_sensor runout"}, {"role", 5}},
                             {{"klipper_name", "filament_switch_sensor toolhead"},
                              {"role", "toolhead"},
                              {"enabled", "yes"}},
                             {{"klipper_name", "filament_motion_sensor encoder"},
                              {"role", "entry"},
                              {"lane", "two"}},
                         })}};
    mgr().set_master_enabled(false);
    mgr().load_settings();
    filament_settings_slot() = previous;

    // A role that is not a string reads as none, like an unknown role name.
    const auto configs = mgr().get_sensors();
    CHECK(find_config(configs, "filament_switch_sensor runout")->role == FilamentSensorRole::NONE);
    CHECK(find_config(configs, "filament_switch_sensor toolhead")->role ==
          FilamentSensorRole::TOOLHEAD);
    CHECK(find_config(configs, "filament_switch_sensor toolhead")->enabled);
    CHECK(find_config(configs, "filament_motion_sensor encoder")->role ==
          FilamentSensorRole::ENTRY);
    CHECK(find_config(configs, "filament_motion_sensor encoder")->lane == -1);
    CHECK(mgr().is_master_enabled());
}

TEST_CASE_METHOD(FilamentSensorTestFixture,
                 "FilamentSensorManager - rediscovery keeps the user's role choice",
                 "[filament][discovery]") {
    discover_test_sensors();
    mgr().set_role("filament_switch_sensor runout", static_cast<uint8_t>(FilamentSensorRole::NONE));
    mgr().set_role("filament_switch_sensor toolhead",
                   static_cast<uint8_t>(FilamentSensorRole::TOOLHEAD));

    // The configfile pass runs discovery again without reloading settings.
    discover_test_sensors();
    auto configs = mgr().get_sensors();
    CHECK(find_config(configs, "filament_switch_sensor runout")->role == FilamentSensorRole::NONE);
    CHECK(find_config(configs, "filament_switch_sensor toolhead")->role ==
          FilamentSensorRole::TOOLHEAD);

    // A runout-named sensor new to a later discovery gets the name default.
    discover_filament_sensors(
        mgr(), {"filament_switch_sensor toolhead", "filament_switch_sensor runout2"});
    configs = mgr().get_sensors();
    CHECK(find_config(configs, "filament_switch_sensor runout2")->role ==
          FilamentSensorRole::RUNOUT);
    CHECK(find_config(configs, "filament_switch_sensor toolhead")->role ==
          FilamentSensorRole::TOOLHEAD);
}

TEST_CASE_METHOD(FilamentSensorTestFixture,
                 "FilamentSensorManager - a sensor missing from a discovery keeps its reading",
                 "[filament][discovery]") {
    discover_test_sensors();
    update_sensor_state("filament_switch_sensor runout", false);

    discover_filament_sensors(
        mgr(), {"filament_switch_sensor toolhead", "filament_motion_sensor encoder"});
    REQUIRE(mgr().sensor_count() == 2);
    CHECK_FALSE(mgr().has_any_runout());

    // Back on the next reconnect, with the reading it had.
    discover_test_sensors();
    CHECK(mgr().has_any_runout());
}

TEST_CASE_METHOD(FilamentSensorTestFixture,
                 "FilamentSensorManager - config revision ticks on configuration, not readings",
                 "[filament][subjects]") {
    discover_test_sensors();
    lv_subject_t* revision = mgr().get_config_revision_subject();
    const int start = lv_subject_get_int(revision);

    update_sensor_state("filament_switch_sensor runout", false);
    CHECK(lv_subject_get_int(revision) == start);

    mgr().set_enabled("filament_switch_sensor toolhead", false);
    CHECK(lv_subject_get_int(revision) == start + 1);

    mgr().set_role("filament_switch_sensor toolhead",
                   static_cast<uint8_t>(FilamentSensorRole::TOOLHEAD));
    CHECK(lv_subject_get_int(revision) == start + 2);

    mgr().set_master_enabled(false);
    CHECK(lv_subject_get_int(revision) == start + 3);
}

// Filament reads no config sections, so the configfile pass leaves its
// per-connect state alone.
TEST_CASE_METHOD(FilamentSensorTestFixture,
                 "FilamentSensorManager - the configfile pass does not reset the connection",
                 "[filament][discovery]") {
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"filament_switch_sensor runout"}));
    mgr().discover(hw);
    FilamentSensorManagerTestAccess::clear_startup_grace_period(mgr());
    update_sensor_state("filament_switch_sensor runout", true);
    REQUIRE_FALSE(mgr().is_in_startup_grace_period());
    REQUIRE(FilamentSensorManagerTestAccess::initial_status_received(mgr()));

    PrinterDiscovery configured = hw;
    configured.parse_config_keys(
        json{{"filament_switch_sensor runout", {{"pause_on_runout", "True"}}}});
    helix::sensors::rediscover_from_config(configured);

    CHECK_FALSE(mgr().is_in_startup_grace_period());
    CHECK(FilamentSensorManagerTestAccess::initial_status_received(mgr()));
}

// Setting a subject runs its observers synchronously. One that calls back into
// the manager from another thread (AmsState under its own lock does) would wait
// forever if the refresh held the manager's mutex.
TEST_CASE_METHOD(FilamentSensorTestFixture,
                 "a runout observer calling set_role during refresh does not deadlock",
                 "[filament][threading]") {
    discover_test_sensors(); // "runout" takes RUNOUT by name
    update_sensor_state("filament_switch_sensor runout", true);

    struct Probe {
        bool fired = false;
        bool finished_in_time = false;
        std::thread worker;
    } probe;
    ObserverGuard observer = helix::ui::observe<int>(
        mgr().get_any_runout_subject(), &probe,
        [](Probe* p, int any_runout) {
            if (any_runout != 1 || p->fired) {
                return;
            }
            p->fired = true;
            std::promise<void> promise;
            std::future<void> done = promise.get_future();
            p->worker = std::thread([promise = std::move(promise)]() mutable {
                FilamentSensorManager::instance().set_role(
                    "filament_switch_sensor toolhead",
                    static_cast<uint8_t>(FilamentSensorRole::TOOLHEAD));
                promise.set_value();
            });
            p->finished_in_time =
                done.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        },
        mgr().subjects_lifetime(), helix::ui::Dispatch::Immediate);

    // Deferred publishing keeps the worker's refresh off LVGL: it queues, and the
    // main thread runs it after the join.
    mgr().set_sync_mode(false);
    update_sensor_state("filament_switch_sensor runout", false);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    if (probe.worker.joinable()) {
        probe.worker.join();
    }
    helix::ui::UpdateQueue::instance().drain_until_empty();
    mgr().set_sync_mode(true);
    observer.reset();

    REQUIRE(probe.fired);
    CHECK(probe.finished_in_time);
    CHECK(find_config(mgr().get_sensors(), "filament_switch_sensor toolhead")->role ==
          FilamentSensorRole::TOOLHEAD);
}

// A deferral queued before deinit_subjects() must not land on the subjects a
// later init_subjects() creates.
TEST_CASE_METHOD(FilamentSensorTestFixture,
                 "FilamentSensorManager - deferred update dropped after deinit",
                 "[filament][lifetime]") {
    discover_test_sensors();
    mgr().set_role("filament_switch_sensor runout",
                   static_cast<uint8_t>(FilamentSensorRole::RUNOUT));
    mgr().set_sync_mode(false);

    update_sensor_state("filament_switch_sensor runout", false);
    mgr().deinit_subjects();
    // The refresh queued above runs with no subjects to land on.
    helix::ui::UpdateQueue::instance().drain_until_empty();
    mgr().init_subjects();
    REQUIRE(lv_subject_get_int(mgr().get_runout_detected_subject()) == -1);
    // init_subjects() publishes the current reading.
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(lv_subject_get_int(mgr().get_runout_detected_subject()) == 0);

    update_sensor_state("filament_switch_sensor runout", true);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(lv_subject_get_int(mgr().get_runout_detected_subject()) == 1);
    mgr().set_sync_mode(true);
}

// The filament manager's subjects are reachable from XML under their own names.
TEST_CASE_METHOD(FilamentSensorTestFixture,
                 "FilamentSensorManager - subjects are reachable from XML", "[filament]") {
    mgr().deinit_subjects();
    mgr().init_subjects();

    REQUIRE(lv_xml_get_subject(nullptr, "filament_runout_detected") ==
            mgr().get_runout_detected_subject());
    REQUIRE(lv_xml_get_subject(nullptr, "filament_sensor_count") == mgr().count_subject());
}

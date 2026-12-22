// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_probe_sensor_manager.cpp
 * @brief ProbeSensorManager on the SensorManager base: discovery from objects and
 *        config sections, the single-probe Z_PROBE default, status parsing, the
 *        per-type subscriptions, the z_offset seed and the persisted settings shape.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/golden_json.h"
#include "../test_helpers/sensor_manager_test_access.h"
#include "config.h"
#include "core/update_queue.h"
#include "hardware_object_table.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "probe_sensor_manager.h"
#include "probe_sensor_types.h"

#include <spdlog/spdlog.h>

#include <cmath>
#include <fstream>
#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::sensors;
using json = nlohmann::json;

namespace helix::sensors {
class ProbeSensorManagerTestAccess {
  public:
    static void reset(ProbeSensorManager& obj) {
        SensorManagerTestAccess::reconcile(obj, {});
        std::lock_guard<std::recursive_mutex> lock(obj.mutex());
        obj.readings_.clear();
        obj.folded_probe_.clear();
        obj.probe_object_owner_.clear();
        obj.folded_z_offsets_.clear();
        obj.type_override_ = ProbeSensorType::STANDARD;
        obj.set_sync_mode(true);
        if (obj.subjects_initialized()) {
            lv_subject_set_int(&obj.z_offset_, -1);
        }
    }

    /// Reading of the enabled, available Z_PROBE holder.
    static std::optional<ProbeSensorState> z_probe_reading(ProbeSensorManager& obj) {
        std::lock_guard<std::recursive_mutex> lock(obj.mutex());
        const auto* reading = obj.z_probe_reading_locked();
        return reading ? std::optional<ProbeSensorState>(*reading) : std::nullopt;
    }
};
} // namespace helix::sensors

namespace {

constexpr uint8_t kNone = static_cast<uint8_t>(ProbeSensorRole::NONE);
constexpr uint8_t kZProbe = static_cast<uint8_t>(ProbeSensorRole::Z_PROBE);

/// Objects as printer.objects.list reports them, config sections as configfile.config does.
PrinterDiscovery discovery_of(const std::vector<std::string>& objects,
                              const json& config = json::object()) {
    PrinterDiscovery hw;
    hw.parse_objects(json(objects));
    hw.parse_config_keys(config);
    return hw;
}

json& probe_slot() {
    Config* cfg = Config::get_instance();
    return cfg->get_json(cfg->df() + "probe_sensors");
}

class ProbeSensorTestFixture : public LVGLTestFixture {
  public:
    ProbeSensorTestFixture() : saved_slot_(probe_slot()) {
        probe_slot() = json::object();
        mgr().init_subjects();
        ProbeSensorManagerTestAccess::reset(mgr());
    }

    ~ProbeSensorTestFixture() override {
        ProbeSensorManagerTestAccess::reset(mgr());
        probe_slot() = saved_slot_;
    }

  protected:
    ProbeSensorManager& mgr() {
        return ProbeSensorManager::instance();
    }

    void discover(const std::vector<std::string>& objects, const json& config = json::object()) {
        mgr().discover(discovery_of(objects, config));
    }

    // Two specific (non-STANDARD) types, so no alias dedup applies and no single-probe
    // default is assigned.
    void discover_test_sensors() {
        discover({"bltouch", "smart_effector"});
    }

    void set_role(const std::string& klipper_name, ProbeSensorRole role) {
        mgr().set_role(klipper_name, static_cast<uint8_t>(role));
    }

    uint8_t role_of(const std::string& klipper_name) {
        SensorEntry e;
        REQUIRE(mgr().find(klipper_name, e));
        return e.role;
    }

    std::optional<ProbeSensorState> z_state() {
        return ProbeSensorManagerTestAccess::z_probe_reading(mgr());
    }

    int z_offset_subject() {
        return lv_subject_get_int(mgr().get_probe_z_offset_subject());
    }

    void update_sensor_state(const std::string& klipper_name, float last_z_result) {
        json status;
        status[klipper_name]["last_z_result"] = last_z_result;
        mgr().update_from_status(status);
    }

  private:
    json saved_slot_;
};

} // namespace

TEST_CASE("ProbeSensorTypes - type string conversion", "[probe][types]") {
    const std::pair<ProbeSensorType, const char*> rows[] = {
        {ProbeSensorType::STANDARD, "standard"},
        {ProbeSensorType::BLTOUCH, "bltouch"},
        {ProbeSensorType::SMART_EFFECTOR, "smart_effector"},
        {ProbeSensorType::EDDY_CURRENT, "eddy_current"},
        {ProbeSensorType::CARTOGRAPHER, "cartographer"},
        {ProbeSensorType::BEACON, "beacon"},
        {ProbeSensorType::TAP, "tap"},
        {ProbeSensorType::KLICKY, "klicky"},
        {ProbeSensorType::LOADCELL, "loadcell"},
    };
    for (const auto& [type, text] : rows) {
        CAPTURE(text);
        CHECK(probe_type_to_string(type) == text);
        CHECK(probe_type_from_string(text) == type);
    }
    CHECK(probe_type_from_string("invalid") == ProbeSensorType::STANDARD);
    CHECK(probe_type_from_string("") == ProbeSensorType::STANDARD);
    CHECK(probe_type_to_display_string(ProbeSensorType::LOADCELL) == "Load Cell");
}

// Sensor Discovery Tests

TEST_CASE_METHOD(ProbeSensorTestFixture, "ProbeSensorManager - discovery", "[probe][discovery]") {
    struct Sensor {
        const char* klipper_name;
        const char* sensor_name;
        ProbeSensorType type;
    };
    struct Row {
        std::vector<std::string> objects;
        std::vector<Sensor> sensors;
        ProbeSensorRole role; ///< of every sensor
    };
    using T = ProbeSensorType;
    using R = ProbeSensorRole;
    const Row rows[] = {
        {{"probe"}, {{"probe", "probe", T::STANDARD}}, R::Z_PROBE},
        {{"bltouch"}, {{"bltouch", "bltouch", T::BLTOUCH}}, R::Z_PROBE},
        {{"smart_effector"}, {{"smart_effector", "smart_effector", T::SMART_EFFECTOR}}, R::Z_PROBE},
        {{"probe_eddy_current btt"},
         {{"probe_eddy_current btt", "btt", T::EDDY_CURRENT}},
         R::Z_PROBE},
        {{"cartographer"}, {{"cartographer", "cartographer", T::CARTOGRAPHER}}, R::Z_PROBE},
        {{"beacon"}, {{"beacon", "beacon", T::BEACON}}, R::Z_PROBE},
        {{"bltouch", "smart_effector", "probe_eddy_current scanner"},
         {{"bltouch", "bltouch", T::BLTOUCH},
          {"smart_effector", "smart_effector", T::SMART_EFFECTOR},
          {"probe_eddy_current scanner", "scanner", T::EDDY_CURRENT}},
         R::NONE},
        // The generic object and an eddy object are aliases of the specific probe.
        {{"probe", "bltouch"}, {{"bltouch", "bltouch", T::BLTOUCH}}, R::Z_PROBE},
        {{"probe_eddy_current carto", "cartographer"},
         {{"cartographer", "cartographer", T::CARTOGRAPHER}},
         R::Z_PROBE},
        {{"beacon", "probe_eddy_current beacon_probe", "probe"},
         {{"beacon", "beacon", T::BEACON}},
         R::Z_PROBE},
        {{"probe", "filament_switch_sensor runout", "temperature_sensor chamber", "extruder"},
         {{"probe", "probe", T::STANDARD}},
         R::Z_PROBE},
        // Klicky is known only by its macros.
        {{"probe", "gcode_macro ATTACH_PROBE", "gcode_macro DOCK_PROBE"},
         {{"probe", "probe", T::KLICKY}},
         R::Z_PROBE},
        {{"probe", "gcode_macro _Probe_Deploy", "gcode_macro _Probe_Stow"},
         {{"probe", "probe", T::KLICKY}},
         R::Z_PROBE},
        {{"probe", "gcode_macro START_PRINT", "gcode_macro END_PRINT"},
         {{"probe", "probe", T::STANDARD}},
         R::Z_PROBE},
    };
    for (const auto& row : rows) {
        CAPTURE(row.objects);
        ProbeSensorManagerTestAccess::reset(mgr());
        discover(row.objects);
        const auto configs = mgr().get_sensors();
        REQUIRE(configs.size() == row.sensors.size());
        for (size_t i = 0; i < configs.size(); i++) {
            CHECK(configs[i].klipper_name == row.sensors[i].klipper_name);
            CHECK(configs[i].sensor_name == row.sensors[i].sensor_name);
            CHECK(configs[i].type == row.sensors[i].type);
            CHECK(configs[i].role == row.role);
            CHECK(configs[i].enabled);
        }
        CHECK(lv_subject_get_int(mgr().count_subject()) == static_cast<int>(configs.size()));
    }

    // Each discovery replaces the list, down to nothing.
    discover({});
    CHECK(mgr().sensor_count() == 0);
    CHECK(lv_subject_get_int(mgr().count_subject()) == 0);
}

// Role Assignment Tests

TEST_CASE_METHOD(ProbeSensorTestFixture, "ProbeSensorManager - role assignment", "[probe][roles]") {
    struct Row {
        std::vector<std::pair<const char*, ProbeSensorRole>> sets;
        uint8_t bltouch;
        uint8_t smart_effector;
    };
    using R = ProbeSensorRole;
    const Row rows[] = {
        {{{"bltouch", R::Z_PROBE}}, kZProbe, kNone},
        {{{"bltouch", R::Z_PROBE}, {"smart_effector", R::Z_PROBE}}, kNone, kZProbe},
        {{{"bltouch", R::Z_PROBE}, {"bltouch", R::NONE}}, kNone, kNone},
        {{{"nonexistent_sensor", R::Z_PROBE}}, kNone, kNone},
    };
    for (const auto& row : rows) {
        CAPTURE(row.sets.size(), row.bltouch, row.smart_effector);
        ProbeSensorManagerTestAccess::reset(mgr());
        discover_test_sensors();
        for (const auto& [name, role] : row.sets) {
            set_role(name, role);
        }
        CHECK(role_of("bltouch") == row.bltouch);
        CHECK(role_of("smart_effector") == row.smart_effector);
    }
}

// State Update Tests

// `has` is false while no section or status has named an offset: unknown, not zero.
TEST_CASE_METHOD(ProbeSensorTestFixture,
                 "ProbeSensorManager - configured and reported values from status frames",
                 "[probe][state][discovery][config][loadcell]") {
    struct Row {
        const char* name;
        json config;
        std::vector<json> frames; ///< the "probe" object's fields
        float z_offset;
        bool has;
        float last_z;
        bool triggered;
    };
    const json seeded = {{"probe", {{"z_offset", "-0.250"}}}};
    const Row rows[] = {
        {"config string", seeded, {}, -0.25f, true, 0.0f, false},
        {"config number", {{"probe", {{"z_offset", -1.5f}}}}, {}, -1.5f, true, 0.0f, false},
        {"non-numeric config", {{"probe", {{"z_offset", "oops"}}}}, {}, 0.0f, false, 0.0f, false},
        {"another section's offset",
         {{"unknown_sensor", {{"z_offset", "-0.5"}}}},
         {},
         0.0f,
         false,
         0.0f,
         false},
        {"a null offset stays unknown", {}, {{{"z_offset", nullptr}}}, 0.0f, false, 0.0f, false},
        {"a published zero is known", {}, {{{"z_offset", 0.0f}}}, 0.0f, true, 0.0f, false},
        {"a null offset keeps the configured one",
         seeded,
         {{{"last_z_result", 0.1f}, {"z_offset", nullptr}}},
         -0.25f,
         true,
         0.1f,
         false},
        // Creality K1's Z_OFFSET_APPLY_PROBE moves it live, without a restart.
        {"a live offset wins", seeded, {{{"z_offset", -0.5f}}}, -0.5f, true, 0.0f, false},
        {"a null result keeps the last",
         {},
         {{{"last_z_result", 0.5f}}, {{"last_z_result", nullptr}}},
         0.0f,
         false,
         0.5f,
         false},
        {"result and query",
         {},
         {{{"last_z_result", 0.125f}, {"last_query", true}}},
         0.0f,
         false,
         0.125f,
         true},
        {"Cartographer's integer query", {}, {{{"last_query", 1}}}, 0.0f, false, 0.0f, true},
        {"integer 0", {}, {{{"last_query", 1}}, {{"last_query", 0}}}, 0.0f, false, 0.0f, false},
        {"a null or absent query keeps the last",
         {},
         {{{"last_query", true}}, {{"last_query", nullptr}}, {{"last_z_result", 0.2f}}},
         0.0f,
         false,
         0.2f,
         true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        ProbeSensorManagerTestAccess::reset(mgr());
        discover({"probe"}, row.config.is_null() ? json::object() : row.config);
        for (const auto& frame : row.frames) {
            mgr().update_from_status(json{{"probe", frame}});
        }
        // Another object's status, and an empty one, change nothing.
        mgr().update_from_status(json{{"unknown_sensor", {{"last_z_result", 9.0}}}});
        mgr().update_from_status(json::object());

        CHECK(mgr().sensor_count() == 1);
        const auto state = z_state();
        REQUIRE(state.has_value());
        CHECK(state->z_offset == Catch::Approx(row.z_offset));
        CHECK(mgr().get_z_offset() == Catch::Approx(row.z_offset));
        CHECK(mgr().has_z_offset() == row.has);
        CHECK(state->last_z_result == Catch::Approx(row.last_z));
        CHECK(state->triggered == row.triggered);
        if (row.has) {
            CHECK(z_offset_subject() == static_cast<int>(std::lround(row.z_offset * 1000)));
        }
    }
}

// Subject Value Tests

TEST_CASE_METHOD(ProbeSensorTestFixture, "ProbeSensorManager - z_offset subject",
                 "[probe][subjects]") {
    struct Row {
        const char* name;
        bool hold_z;
        std::optional<float> offset;
        bool disable;
        int subject; ///< microns, -1 with no usable holder
    };
    const Row rows[] = {
        {"no holder", false, std::nullopt, false, -1},
        {"holder, nothing reported", true, std::nullopt, false, 0},
        {"holder in microns", true, -0.125f, false, -125},
        // 2.047f times 1000 is 2046.9999; truncation would read 2.046mm.
        {"rounded to the micron", true, 2.047f, false, 2047},
        // A first reported zero is news: it makes the offset known.
        {"a first zero", true, 0.0f, false, 0},
        {"disabled holder", true, -0.125f, true, -1},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        ProbeSensorManagerTestAccess::reset(mgr());
        discover_test_sensors();
        if (row.hold_z) {
            set_role("bltouch", ProbeSensorRole::Z_PROBE);
        }
        CHECK_FALSE(mgr().has_z_offset());
        const int revision = lv_subject_get_int(mgr().revision_subject());
        if (row.offset) {
            json status;
            status["bltouch"]["z_offset"] = *row.offset;
            mgr().update_from_status(status);
            CHECK(mgr().has_z_offset() == row.hold_z);
            CHECK(lv_subject_get_int(mgr().revision_subject()) != revision);
        }
        if (row.disable) {
            mgr().set_enabled("bltouch", false);
            CHECK_FALSE(z_state().has_value());
        }
        CHECK(z_offset_subject() == row.subject);
    }
}

// Config Persistence Tests

namespace {
json load_probe_fixture() {
    std::ifstream in(helix::test::golden_path("sensor_settings", "probe"));
    REQUIRE(in.good());
    json j = json::parse(in, nullptr, false);
    REQUIRE_FALSE(j.is_discarded());
    return j;
}
} // namespace

TEST_CASE_METHOD(ProbeSensorTestFixture, "ProbeSensorManager - saved config reads back",
                 "[probe][config]") {
    const json fixture = load_probe_fixture();

    discover({"probe_eddy_current btt_eddy", "bltouch"});
    probe_slot() = fixture;
    mgr().load_settings();
    CHECK(role_of("probe_eddy_current btt_eddy") == kZProbe);
    CHECK(role_of("bltouch") == kNone);
    SensorEntry bltouch;
    REQUIRE(mgr().find("bltouch", bltouch));
    CHECK_FALSE(bltouch.enabled);

    probe_slot() = json::object();
    mgr().save_settings();
    INFO("expected " << fixture.dump());
    CHECK(probe_slot().dump() == fixture.dump());
}

// Config-only probe sections

TEST_CASE_METHOD(ProbeSensorTestFixture, "ProbeSensorManager - config-only probe sections",
                 "[probe][discovery][config]") {
    SECTION("load_cell_probe beside the probe object types it and feeds its z_offset") {
        discover({"probe"}, json{{"load_cell_probe", {{"z_offset", "-0.185"}}}});
        REQUIRE(mgr().sensor_count() == 1);
        auto configs = mgr().get_sensors();
        REQUIRE(configs[0].klipper_name == "probe");
        REQUIRE(configs[0].type == ProbeSensorType::LOADCELL);
        REQUIRE(configs[0].role == ProbeSensorRole::Z_PROBE);
        REQUIRE(z_state()->z_offset == Catch::Approx(-0.185f));
    }

    SECTION("dockable_probe beside the probe object is not a second sensor") {
        discover({"probe"}, json{{"dockable_probe", {{"z_offset", "1.0"}}}});
        REQUIRE(mgr().sensor_count() == 1);
        REQUIRE(mgr().get_sensors()[0].type == ProbeSensorType::STANDARD);
        REQUIRE(z_state()->z_offset == Catch::Approx(1.0f));
    }

    SECTION("a probe section of its own wins over an alias section") {
        discover({"probe"}, json{{"probe", {{"z_offset", "-2.0"}}},
                                 {"dockable_probe", {{"z_offset", "1.0"}}}});
        REQUIRE(z_state()->z_offset == Catch::Approx(-2.0f));
    }

    // A Snapmaker U1 configures its probe as one [inductance_coil <extruder>] per
    // head and has no [probe] section; the probe object names the first head's coil.
    SECTION("inductance_coil sections beside the probe object feed its z_offset") {
        discover({"probe", "inductance_coil extruder", "inductance_coil extruder1",
                  "inductance_coil extruder2", "inductance_coil extruder3", "extruder"},
                 json{{"inductance_coil extruder", {{"z_offset", "-0.05"}}},
                      {"inductance_coil extruder1", {{"z_offset", "0.0"}}},
                      {"inductance_coil extruder2", {{"z_offset", "0.0"}}},
                      {"inductance_coil extruder3", {{"z_offset", "0.0"}}}});
        REQUIRE(mgr().sensor_count() == 1);
        auto configs = mgr().get_sensors();
        REQUIRE(configs[0].klipper_name == "probe");
        REQUIRE(configs[0].type == ProbeSensorType::EDDY_CURRENT);
        REQUIRE(mgr().has_z_offset());
        REQUIRE(mgr().get_z_offset() == Catch::Approx(-0.05f));

        // The U1's probe publishes no z_offset: the configured one stays.
        json status;
        status["probe"]["name"] = "inductance_coil extruder";
        status["probe"]["last_z_result"] = 0.0f;
        status["probe"]["z_offset"] = nullptr;
        mgr().update_from_status(status);
        REQUIRE(mgr().get_z_offset() == Catch::Approx(-0.05f));
        REQUIRE(z_offset_subject() == -50);
    }

    // Jacobean's K2 keeps its strain-gauge probe's config in [prtouch], and keeps
    // that section beside a Cartographer, which is then the probe.
    SECTION("a prtouch section supplies the probe's z_offset unless another probe is fitted") {
        const json config = {{"prtouch", {{"z_offset", "-0.125"}}}};
        discover({"probe", "prtouch"}, config);
        REQUIRE(mgr().sensor_count() == 1);
        REQUIRE(mgr().get_z_offset() == Catch::Approx(-0.125f));
        CHECK(mgr().get_sensors()[0].type == ProbeSensorType::PRTOUCH_V3);

        discover({"probe", "cartographer", "prtouch"}, config);
        CHECK_FALSE(mgr().get_z_offset() == Catch::Approx(-0.125f));
        CHECK(mgr().get_sensors()[0].type == ProbeSensorType::CARTOGRAPHER);
    }

    // Each U1 head has its own coil and offset; the probe status names the active one.
    SECTION("the coil the probe status names supplies the z_offset") {
        discover({"probe", "inductance_coil extruder", "inductance_coil extruder1",
                  "inductance_coil extruder2", "inductance_coil extruder3", "extruder"},
                 json{{"inductance_coil extruder", {{"z_offset", "-0.05"}}},
                      {"inductance_coil extruder1", {{"z_offset", "-0.10"}}},
                      {"inductance_coil extruder2", {{"z_offset", "-0.20"}}},
                      {"inductance_coil extruder3", {{"z_offset", "-0.30"}}}});
        REQUIRE(mgr().get_z_offset() == Catch::Approx(-0.05f));

        json status;
        status["probe"]["name"] = "inductance_coil extruder2";
        status["probe"]["z_offset"] = nullptr;
        mgr().update_from_status(status);
        REQUIRE(mgr().get_z_offset() == Catch::Approx(-0.20f));
        REQUIRE(z_offset_subject() == -200);

        // A later update without a name keeps the active coil's offset.
        json reading;
        reading["probe"]["last_z_result"] = 0.1f;
        mgr().update_from_status(reading);
        REQUIRE(mgr().get_z_offset() == Catch::Approx(-0.20f));

        // A tool change names another coil.
        json change;
        change["probe"]["name"] = "inductance_coil extruder3";
        mgr().update_from_status(change);
        REQUIRE(mgr().get_z_offset() == Catch::Approx(-0.30f));

        // A name that is no folded section leaves the offset alone.
        json other;
        other["probe"]["name"] = "probe";
        mgr().update_from_status(other);
        REQUIRE(mgr().get_z_offset() == Catch::Approx(-0.30f));

        // A live z_offset wins over the configured one.
        json live;
        live["probe"]["name"] = "inductance_coil extruder1";
        live["probe"]["z_offset"] = -0.42f;
        mgr().update_from_status(live);
        REQUIRE(mgr().get_z_offset() == Catch::Approx(-0.42f));
    }

    SECTION("with no probe object the section is the sensor") {
        discover({}, json{{"load_cell_probe", {{"z_offset", "0.5"}}}});
        REQUIRE(mgr().sensor_count() == 1);
        REQUIRE(mgr().get_sensors()[0].klipper_name == "load_cell_probe");
        REQUIRE(mgr().get_sensors()[0].type == ProbeSensorType::LOADCELL);
    }
}

// A K2 Plus on Jacobean firmware with a Cartographer added: the Cartographer
// registers Klipper's probe object, and the nozzle load cell stays a probe of
// its own (#2263).
TEST_CASE_METHOD(ProbeSensorTestFixture, "ProbeSensorManager - active probe", "[probe][active]") {
    const json k2_plus = {{"cartographer", {{"register_as_probe", "True"}}},
                          {"load_cell_probe", {{"register_as_probe", "False"}}},
                          {"prtouch", {{"z_offset", "-0.125"}}}};
    const json load_cell_is_probe = {{"cartographer", {{"register_as_probe", "False"}}},
                                     {"load_cell_probe", {{"register_as_probe", "True"}}}};
    auto saved_none = [](const std::vector<const char*>& names) {
        json sensors = json::array();
        for (const char* name : names) {
            sensors.push_back({{"klipper_name", name}, {"role", "none"}});
        }
        return json{{"sensors", sensors}};
    };
    using R = ProbeSensorRole;
    constexpr int kUnchecked = -2;

    struct Row {
        const char* name;
        std::vector<std::string> objects;
        json config;
        json saved; ///< probe_sensors settings loaded after discovery, or null
        const char* set_name;
        R set_role_to;
        const char* active; ///< nullptr: no active probe
        int subject;        ///< z_offset after the probe object reports -0.25
    };
    const std::vector<std::string> k2 = {"probe", "cartographer"};
    const Row rows[] = {
        {"the probe behind Klipper's probe object", k2, k2_plus, nullptr, nullptr, R::NONE,
         "cartographer", -250},
        {"a load cell that registers as the probe", k2, load_cell_is_probe, nullptr, nullptr,
         R::NONE, "probe", kUnchecked},
        {"an assigned role wins", k2, k2_plus, nullptr, "load_cell_probe", R::Z_PROBE,
         "load_cell_probe", kUnchecked},
        {"a none the user chose", k2, k2_plus, nullptr, "cartographer", R::NONE, nullptr, -1},
        {"saved roles of none", k2, k2_plus, saved_none({"cartographer", "load_cell_probe"}),
         nullptr, R::NONE, "cartographer", -250},
        {"a single sensor with a stored none",
         {"bltouch"},
         {},
         saved_none({"bltouch"}),
         nullptr,
         R::NONE,
         "bltouch",
         kUnchecked},
        {"no sensor", {}, {}, nullptr, nullptr, R::NONE, nullptr, kUnchecked},
        {"several, no probe object",
         {"bltouch", "smart_effector"},
         {},
         nullptr,
         nullptr,
         R::NONE,
         nullptr,
         kUnchecked},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        ProbeSensorManagerTestAccess::reset(mgr());
        probe_slot() = json::object();
        discover(row.objects, row.config.is_null() ? json::object() : row.config);
        if (!row.saved.is_null()) {
            probe_slot() = row.saved;
            mgr().load_settings();
        }
        mgr().update_from_status(json{{"probe", {{"z_offset", -0.25}}}});
        if (row.set_name) {
            set_role(row.set_name, row.set_role_to);
        }
        const auto active = mgr().active_probe();
        REQUIRE(active.has_value() == (row.active != nullptr));
        if (row.active) {
            CHECK(active->klipper_name == row.active);
        }
        if (row.subject != kUnchecked) {
            CHECK(z_offset_subject() == row.subject);
        }
    }

    // The K2's load cell does not register as the probe: a sensor of its own, a plain row.
    ProbeSensorManagerTestAccess::reset(mgr());
    probe_slot() = json::object();
    discover(k2, k2_plus);
    CHECK(mgr().active_probe()->type == ProbeSensorType::CARTOGRAPHER);
    CHECK(role_of("cartographer") == kZProbe);
    CHECK(role_of("load_cell_probe") == kNone);
    SensorEntry probe;
    CHECK_FALSE(mgr().find("probe", probe));
    const auto entries = mgr().entries();
    REQUIRE(entries.size() == 2);
    REQUIRE(entries[1].klipper_name == "load_cell_probe");
    CHECK(static_cast<ProbeSensorType>(entries[1].type) == ProbeSensorType::LOADCELL);
    CHECK(entries[1].available);
    const auto view = mgr().row(1);
    CHECK(view.name == "Load Cell");
    CHECK(view.detail == "load_cell_probe");
    CHECK(view.held_role_label.empty());
}

// PrinterState sets the override once per printer type, so it must outlive the
// configfile pass's second discover(), which re-derives types from object names.
TEST_CASE_METHOD(ProbeSensorTestFixture,
                 "ProbeSensorManager - probe type override survives rediscovery",
                 "[probe][discovery]") {
    discover({"probe"});
    mgr().set_probe_type_override(ProbeSensorType::PRTOUCH_V2);
    REQUIRE(mgr().get_sensors()[0].type == ProbeSensorType::PRTOUCH_V2);

    rediscover_from_config(discovery_of({"probe"}, json{{"probe", {{"z_offset", "0.1"}}}}));
    CHECK(mgr().get_sensors()[0].type == ProbeSensorType::PRTOUCH_V2);

    // A printer type without one clears it for the next discovery.
    mgr().set_probe_type_override(ProbeSensorType::STANDARD);
    discover({"probe"});
    CHECK(mgr().get_sensors()[0].type == ProbeSensorType::STANDARD);
}

// The override is the printer's, read from its database entry: forgetting the
// printer (deinit_subjects(), on a switch) forgets it, so a next printer whose
// type is never set starts from STANDARD.
TEST_CASE_METHOD(ProbeSensorTestFixture,
                 "ProbeSensorManager - forgetting the printer forgets the probe type override",
                 "[probe][discovery]") {
    PrinterState state;
    state.init_subjects(false);
    state.set_printer_type_sync("Creality K2 Plus");
    discover({"probe"});
    REQUIRE(mgr().get_sensors()[0].type == ProbeSensorType::PRTOUCH_V3);

    state.deinit_subjects();
    discover({"probe"});
    CHECK(mgr().get_sensors()[0].type == ProbeSensorType::STANDARD);
}

// PrinterState::set_printer_type_internal's override, from a database entry.
TEST_CASE_METHOD(ProbeSensorTestFixture,
                 "ProbeSensorManager - a k2-improvements K2 keeps the probe it reports",
                 "[probe][discovery][k2improvements]") {
    for (const char* printer :
         {"Creality K2 Plus (k2-improvements)", "Creality K2 Pro (k2-improvements)"}) {
        CAPTURE(printer);
        const std::string db_type = PrinterDetector::get_probe_type(printer);
        REQUIRE_FALSE(db_type.empty());
        auto apply_database_override = [&] {
            mgr().set_probe_type_override(probe_type_from_string(db_type));
        };

        // The mod run without Cartographer leaves PRTouch behind a plain probe,
        // typed as the stock K2 entries type it.
        discover({"probe", "prtouch_v3"});
        apply_database_override();
        REQUIRE(mgr().get_sensors().size() == 1);
        CHECK(mgr().get_sensors()[0].type == ProbeSensorType::PRTOUCH_V3);

        ProbeSensorManagerTestAccess::reset(mgr());
        discover({"cartographer"});
        apply_database_override();
        REQUIRE(mgr().get_sensors().size() == 1);
        CHECK(mgr().get_sensors()[0].type == ProbeSensorType::CARTOGRAPHER);
        ProbeSensorManagerTestAccess::reset(mgr());
    }
}

// Cartographer Status Source Tests

TEST_CASE_METHOD(ProbeSensorTestFixture,
                 "ProbeSensorManager - Cartographer reads the probe object it registers",
                 "[probe][state][cartographer]") {
    discover({"probe", "cartographer"});
    REQUIRE(mgr().sensor_count() == 1);
    REQUIRE(role_of("cartographer") == kZProbe);

    // The cartographer object nests last_z_result per mode; the flat keys live
    // on the probe object.
    json status;
    status["cartographer"] = {{"scan", {{"last_z_result", 9.0}}}, {"touch", nullptr}};
    status["probe"] = {{"name", "cartographer"}, {"last_query", 1}, {"last_z_result", -0.425}};
    mgr().update_from_status(status);

    auto state = z_state();
    REQUIRE(state->last_z_result == Catch::Approx(-0.425f));
    REQUIRE(state->triggered);
}

// Subscriptions

TEST_CASE_METHOD(ProbeSensorTestFixture, "ProbeSensorManager - extra_subscriptions per type",
                 "[probe][subscription]") {
    const auto subs_of = [&](const std::vector<std::string>& objects) {
        return mgr().extra_subscriptions(discovery_of(objects));
    };
    const json full = json::array({"last_query", "last_z_result", "z_offset", "name"});
    const json no_query = json::array({"last_z_result", "z_offset", "name"});

    CHECK(subs_of({"bltouch"}) == json{{"bltouch", full}});
    CHECK(subs_of({"beacon"}) == json{{"beacon", no_query}});
    CHECK(subs_of({"probe_eddy_current btt"}) == json{{"probe_eddy_current btt", no_query}});
    // Cartographer's touch setup is on its own object.
    const json touch = json::array({"touch"});
    CHECK(subs_of({"probe", "cartographer"}) == json{{"probe", full}, {"cartographer", touch}});
    CHECK(subs_of({"bltouch", "probe"}) == json{{"bltouch", full}});
    CHECK(subs_of({"probe_eddy_current carto", "probe", "cartographer"}) ==
          json{{"probe", full}, {"cartographer", touch}});
    CHECK(subs_of({"extruder", "gcode_macro X"}) == json::object());

    // Config-only sections are not Klipper objects: nothing to subscribe.
    CHECK(mgr().extra_subscriptions(discovery_of({}, json{{"dockable_probe", json::object()}})) ==
          json::object());
}

TEST_CASE_METHOD(ProbeSensorTestFixture,
                 "ProbeSensorManager - a probe set up to touch the bed sets Z itself",
                 "[probe][touch]") {
    SECTION("Beacon homing by contact, from its config") {
        discover({"beacon"}, json{{"beacon", {{"home_method", "contact"}}}});
        CHECK(mgr().z_probe_sets_z_by_touch());
        discover({"beacon"}, json{{"beacon", {{"home_method", "proximity"}}}});
        CHECK_FALSE(mgr().z_probe_sets_z_by_touch());
    }

    SECTION("Cartographer with a touch model, from its status") {
        discover({"probe", "cartographer"});
        CHECK_FALSE(mgr().z_probe_sets_z_by_touch());
        mgr().update_from_status(
            json{{"cartographer", {{"touch", {{"current_model", "default"}}}}}});
        CHECK(mgr().z_probe_sets_z_by_touch());
        // An update without the touch field changes nothing.
        mgr().update_from_status(json{{"probe", {{"last_z_result", 0.1}}}});
        CHECK(mgr().z_probe_sets_z_by_touch());
        mgr().update_from_status(json{{"cartographer", {{"touch", {{"current_model", "none"}}}}}});
        CHECK_FALSE(mgr().z_probe_sets_z_by_touch());
    }

    SECTION("a probe with no touch mode never does") {
        discover({"bltouch"}, json{{"bltouch", {{"home_method", "contact"}}}});
        mgr().update_from_status(json{{"bltouch", {{"touch", {{"current_model", "default"}}}}}});
        CHECK_FALSE(mgr().z_probe_sets_z_by_touch());
    }
}

// Outside sync mode a status update reaches the subject only through the queue,
// and a deferral queued before deinit_subjects() is dropped.
TEST_CASE_METHOD(ProbeSensorTestFixture, "ProbeSensorManager - status refresh is deferred",
                 "[probe][lifetime]") {
    discover_test_sensors();
    set_role("bltouch", ProbeSensorRole::Z_PROBE);
    mgr().set_sync_mode(false);

    const auto offset_status = [](float z_offset) {
        json status;
        status["bltouch"]["z_offset"] = z_offset;
        return status;
    };
    mgr().update_from_status(offset_status(0.25f));
    REQUIRE(z_offset_subject() == 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(z_offset_subject() == 250);

    mgr().update_from_status(offset_status(0.5f));
    mgr().deinit_subjects();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    mgr().init_subjects();
    mgr().set_sync_mode(true);
    REQUIRE(z_offset_subject() == -1);
}

// Single probe is the Z probe

// Klipper's bltouch/smart_effector/probe_eddy_current, Beacon and Cartographer all
// register the generic probe object beside their own. The pair is one probe, so a fresh
// install gets Z_PROBE without anyone picking it.
TEST_CASE_METHOD(ProbeSensorTestFixture,
                 "ProbeSensorManager - alias objects still auto-assign Z_PROBE", "[probe][roles]") {
    struct Row {
        std::vector<std::string> objects;
        const char* probe;   ///< the one sensor that holds Z_PROBE
        const char* reports; ///< the object whose status carries the reading
    };
    const Row rows[] = {
        {{"probe"}, "probe", "probe"},
        {{"bltouch", "probe"}, "bltouch", "bltouch"},
        {{"probe", "probe_eddy_current carto", "cartographer"}, "cartographer", "probe"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.objects);
        ProbeSensorManagerTestAccess::reset(mgr());
        discover(row.objects);
        mgr().load_settings(); // nothing saved
        CHECK(role_of(row.probe) == kZProbe);
        update_sensor_state(row.reports, -0.4f);
        CHECK(z_state()->last_z_result == Catch::Approx(-0.4f));
    }

    // A saved explicit role still wins.
    ProbeSensorManagerTestAccess::reset(mgr());
    probe_slot() =
        json{{"sensors", json::array({{{"klipper_name", "smart_effector"}, {"role", "z_probe"}}})}};
    discover({"bltouch", "smart_effector", "probe"});
    mgr().load_settings();
    CHECK(mgr().get_sensors().size() == 2);
    CHECK(role_of("smart_effector") == kZProbe);
    CHECK(role_of("bltouch") == kNone);

    // A stored none on a single probe stays none only when the user chose it
    // (role_user_set); one that was merely saved still reads the probe. Both survive the
    // configfile pass, which discovers again, and the next save.
    for (bool chosen : {true, false}) {
        CAPTURE(chosen);
        ProbeSensorManagerTestAccess::reset(mgr());
        json entry = {
            {"enabled", true}, {"klipper_name", "probe"}, {"role", "none"}, {"type", "standard"}};
        if (chosen) {
            entry["role_user_set"] = true;
        }
        probe_slot() = json{{"sensors", json::array({entry})}};
        const std::string saved = probe_slot().dump();

        discover({"probe"});
        CHECK(role_of("probe") == kZProbe);
        mgr().load_settings();
        CHECK(role_of("probe") == kNone);
        update_sensor_state("probe", 0.25f);
        CHECK(z_state().has_value() != chosen);
        CHECK(mgr().active_probe().has_value() != chosen);

        rediscover_from_config(discovery_of({"probe"}, json{{"probe", {{"z_offset", "-0.250"}}}}));
        CHECK(role_of("probe") == kNone);
        CHECK(z_offset_subject() == (chosen ? -1 : -250));

        // Any Settings edit saves every manager's settings.
        mgr().save_settings();
        CHECK(probe_slot().dump() == saved);
    }
}

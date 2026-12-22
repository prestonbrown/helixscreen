// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_discovery_steps.cpp
 * @brief The discovery-complete step tables: their order, their hw_changed gating and the
 *        print_active decision every wizard and gcode gate in the pass shares.
 *
 * Later steps read what earlier ones stored (hardware before status dispatch, auto-detect
 * before validation, validation before the prompts), so the tables are pinned by name. The
 * core table runs on every build, the firmware included; desktop runs it and then the tail.
 * The walker is exercised against a recording table: running the real steps needs a live
 * printer.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/breadcrumb_capture.h"
#include "../test_helpers/config_restart_offer_scope.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/filament_sensor_manager_test_access.h"
#include "../test_helpers/printer_capture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/zoffset_calibration_test_access.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "chamber_light_sleep_wiring.h"
#include "config.h"
#include "core/update_queue.h"
#include "discovery_steps.h"
#include "filament_sensor_manager.h"
#include "filament_temperature_source.h"
#include "hardware_setup_prompter.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_calibration_state.h"
#include "printer_capabilities_state.h"
#include "printer_detector.h"
#include "printer_fan_state.h"
#include "printer_plugin_status_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "thermal_rate_model.h"
#include "wizard_config_paths.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::DiscoveryContext;
using helix::DiscoveryStep;
using helix::DiscoveryStepRange;
using nlohmann::json;

namespace {

std::vector<std::string>& ran() {
    static std::vector<std::string> v;
    return v;
}

void record_a(DiscoveryContext&) {
    ran().push_back("a");
}
void record_b(DiscoveryContext&) {
    ran().push_back("b");
}
void record_c(DiscoveryContext&) {
    ran().push_back("c");
}

constexpr DiscoveryStep kRecording[] = {
    {"a", false, record_a, "test_a"},
    {"b", true, record_b, "test_b"},
    {"c", false, record_c, nullptr},
};

struct StepFixture : LVGLTestFixture {
    MoonrakerClientMock client;
    MoonrakerAPIMock api;
    helix::PrinterDiscovery snapshot;
    json status = json::object();
    helix::AsyncLifetimeGuard lifetime;
    helix::HardwareSetupPrompter prompter;

    StepFixture()
        : api(client, get_printer_state()),
          prompter(lifetime, [] { return nullptr; }, [] { return nullptr; }) {
        ran().clear();
    }

    DiscoveryContext context(bool hw_changed, long n = 7) {
        return DiscoveryContext{api,    client,     api.hardware(), snapshot,
                                status, &prompter,  nullptr,        nullptr,
                                n,      hw_changed, false};
    }
};

/// Every step desktop runs, in its order: the core table, then the tail.
std::vector<DiscoveryStep> all_steps() {
    std::vector<DiscoveryStep> steps;
    for (const DiscoveryStepRange range :
         {helix::discovery_core_steps(), helix::discovery_tail_steps()}) {
        steps.insert(steps.end(), range.begin(), range.end());
    }
    return steps;
}

std::vector<std::string> names_of(const std::vector<DiscoveryStep>& steps) {
    std::vector<std::string> names;
    for (const DiscoveryStep& step : steps) {
        names.emplace_back(step.name);
    }
    return names;
}

size_t position_of(const std::vector<std::string>& names, const std::string& name) {
    const auto it = std::find(names.begin(), names.end(), name);
    REQUIRE(it != names.end());
    return static_cast<size_t>(it - names.begin());
}

} // namespace

TEST_CASE("the core discovery steps run in this order", "[discovery_steps]") {
    // Hardware lands in PrinterState before the status replay and the fan roles it
    // reads; the heater heal reads the printer type auto-detect stored.
    std::vector<std::string> core;
    for (const DiscoveryStep& step : helix::discovery_core_steps()) {
        core.emplace_back(step.name);
    }
    // clang-format off
    const std::vector<std::string> expected = {
        "set_hardware",            "zoffset_persistence",     "material_zoffset",
        "standalone_dryers",       "spool_tags",              "pa_run_recovery",
        "temp_graph_seed",         "status_dispatch",         "software_versions",
        "auto_detect_printer",     "standard_macros",         "heal_heater_roles",
        "safety_limits",           "helix_plugin_check",      "job_queue_fetch",
        "pending_remap_recovery",  "timelapse_mode_restore",  "settle_light_buttons",
        "hardware_discovered",
    };
    // clang-format on
    CHECK(core == expected);
}

TEST_CASE_METHOD(StepFixture, "the core discovery steps leave the hardware marked discovered",
                 "[discovery_steps]") {
    PrinterState& ps = api.printer_state();
    ps.init_subjects(false);
    ps.capabilities_state().set_hardware_discovered(false);
    auto ctx = context(/*hw_changed=*/false);
    ctx.print_active = true;
    helix::run_discovery_steps(helix::discovery_core_steps(), ctx);
    CHECK(lv_subject_get_int(
              ps.capabilities_state().subject(helix::Capability::HardwareDiscovered)) == 1);
}

TEST_CASE("the tail discovery steps run in this order", "[discovery_steps]") {
    // The prompts come after validation.
    std::vector<std::string> tail;
    for (const DiscoveryStep& step : helix::discovery_tail_steps()) {
        tail.emplace_back(step.name);
    }
    const std::vector<std::string> expected = {
        "update_checker_connected",
        "about_print_hours",
        "nozzle_command_probe",
        "timelapse_events",
        "power_sensor_subscribe",
        "acknowledge_deferred_hardware",
        "validate_hardware",
        "hardware_prompts",
        "telemetry",
        "spoolman_sync",
        "auto_update_check",
        "moonraker_update_channel",
        "filament_temperatures",
        "remote_screen_webcam",
        "manual_probe_autoopen",
        "chamber_light_sleep",
    };
    CHECK(tail == expected);
}

TEST_CASE("desktop's combined order keeps the cross-table dependencies", "[discovery_steps]") {
    const auto names = names_of(all_steps());
    // The status replay writes subjects set_hardware builds.
    CHECK(position_of(names, "set_hardware") < position_of(names, "status_dispatch"));
    // The validator must see the post-preset roles auto-detect and the heal write.
    CHECK(position_of(names, "auto_detect_printer") < position_of(names, "validate_hardware"));
    CHECK(position_of(names, "heal_heater_roles") < position_of(names, "validate_hardware"));
}

TEST_CASE("only the steps that are pure functions of the hardware shape are gated",
          "[discovery_steps]") {
    std::vector<std::string> gated;
    for (const DiscoveryStep& step : all_steps()) {
        CHECK(step.run != nullptr);
        if (step.only_when_hw_changed) {
            gated.emplace_back(step.name);
        }
    }
    CHECK(gated == std::vector<std::string>{"auto_detect_printer", "heal_heater_roles"});
}

TEST_CASE("the discovery breadcrumbs keep their keys", "[discovery_steps]") {
    std::vector<std::string> crumbs;
    for (const DiscoveryStep& step : all_steps()) {
        if (step.breadcrumb) {
            crumbs.emplace_back(step.breadcrumb);
        }
    }
    // The in-step crumbs (pre_set_hw, post_set_hw, post_init_fans) are recorded by
    // set_hardware itself; these are the table's.
    CHECK(crumbs == std::vector<std::string>{"post_status_dispatch", "post_subscribe",
                                             "post_validate", "post_telemetry"});
}

TEST_CASE_METHOD(StepFixture, "a changed hardware shape runs every step", "[discovery_steps]") {
    auto ctx = context(/*hw_changed=*/true);
    helix::run_discovery_steps(DiscoveryStepRange{std::begin(kRecording), std::end(kRecording)},
                               ctx);
    CHECK(ran() == std::vector<std::string>{"a", "b", "c"});
}

TEST_CASE_METHOD(StepFixture, "an unchanged shape skips the gated steps but keeps their crumbs",
                 "[discovery_steps]") {
    auto ctx = context(/*hw_changed=*/false, /*n=*/4242);
    helix::run_discovery_steps(DiscoveryStepRange{std::begin(kRecording), std::end(kRecording)},
                               ctx);

    CHECK(ran() == std::vector<std::string>{"a", "c"});

    const auto lines = helix::capture_breadcrumb_lines();
    auto saw = [&lines](const std::string& crumb) {
        for (const std::string& line : lines) {
            if (line.find("disc") != std::string::npos &&
                line.find(crumb + " 4242") != std::string::npos) {
                return true;
            }
        }
        return false;
    };
    CHECK(saw("test_a"));
    CHECK(saw("test_b")); // skipped, still recorded
}

TEST_CASE("the print_active decision: the discovery status can raise it, never lower it",
          "[discovery_steps][print_active]") {
    const json idle = {{"print_stats", {{"state", "standby"}}}};
    const json printing = {{"print_stats", {{"state", "printing"}}}};

    // A fresh connection mid-print: the subject still holds its initial 0.
    CHECK(helix::discovery_print_active(false, printing));
    CHECK(helix::discovery_print_active(true, idle));
    CHECK(helix::discovery_print_active(true, printing));
    CHECK_FALSE(helix::discovery_print_active(false, idle));
    CHECK_FALSE(helix::discovery_print_active(false, json::object()));
}

namespace {

constexpr const char* kCc1Sensor = "filament_switch_sensor filament_sensor";

/// The global Config swapped for a fresh install and restored on scope exit.
class FreshInstallConfig {
  public:
    FreshInstallConfig()
        : config_(*helix::Config::get_instance()), data_(helix::ConfigTestAccess::data(config_)),
          path_(helix::ConfigTestAccess::path(config_)),
          id_(helix::ConfigTestAccess::active_printer_id(config_)),
          dir_((std::filesystem::temp_directory_path() /
                ("helix_preset_roles_" + std::to_string(getpid())))
                   .string()) {
        std::filesystem::create_directories(dir_);
        helix::ConfigTestAccess::path(config_) = dir_ + "/settings.json";
        helix::ConfigTestAccess::active_printer_id(config_) = "default";
        helix::ConfigTestAccess::data(config_) = {
            {"active_printer_id", "default"},
            {"printers",
             {{"default", {{"moonraker_host", "127.0.0.1"}, {"wizard_completed", false}}}}}};
        get_printer_state().set_printer_type_sync("");
    }
    ~FreshInstallConfig() {
        discover_filament_sensors(helix::FilamentSensorManager::instance(), {});
        helix::ConfigTestAccess::data(config_) = data_;
        helix::ConfigTestAccess::path(config_) = path_;
        helix::ConfigTestAccess::active_printer_id(config_) = id_;
        get_printer_state().set_printer_type_sync("");
        std::filesystem::remove_all(dir_);
    }
    helix::Config& config() {
        return config_;
    }

  private:
    helix::Config& config_;
    json data_;
    std::string path_;
    std::string id_;
    std::string dir_;
};

bool cc1_sensor_is_runout() {
    for (const auto& sensor : helix::FilamentSensorManager::instance().get_sensors()) {
        if (sensor.klipper_name == kCc1Sensor) {
            return sensor.role == helix::FilamentSensorRole::RUNOUT;
        }
    }
    return false;
}

/// Sensors discovered and their config loaded before any preset exists, as startup does.
void discover_cc1_sensor_without_preset(helix::PrinterDiscovery& hw) {
    hw.parse_objects(
        helix::test::load_printer_capture("elegoo_centauri_carbon_objects_list").at("objects"));
    auto& fsm = helix::FilamentSensorManager::instance();
    fsm.discover(hw);
    fsm.load_settings();
}

} // namespace

// A preset applied by the auto-detect step lands after the sensors were discovered and their
// config loaded. The CC1's `filament_sensor` has no role by name, so the preset's role has to
// reach the manager in the same session or the home filament tile stays blank until restart.
TEST_CASE_METHOD(StepFixture, "a preset applied during discovery sets the sensor roles at once",
                 "[discovery_steps][preset][sensors]") {
    FreshInstallConfig fresh;
    discover_cc1_sensor_without_preset(helix::writable_hardware(api));
    REQUIRE_FALSE(cc1_sensor_is_runout());

    fresh.config().set_preset("cc1");
    auto ctx = context(/*hw_changed=*/true);
    for (const DiscoveryStep& step : helix::discovery_core_steps()) {
        if (std::string(step.name) == "auto_detect_printer") {
            step.run(ctx);
        }
    }

    CHECK(cc1_sensor_is_runout());
}

// The wizard and the Printer Manager apply a preset through apply_type_choice, which must
// reload the sensors the same way.
TEST_CASE_METHOD(StepFixture, "a printer type chosen by the user sets the sensor roles at once",
                 "[discovery_steps][preset][sensors]") {
    FreshInstallConfig fresh;
    discover_cc1_sensor_without_preset(helix::writable_hardware(api));
    REQUIRE_FALSE(cc1_sensor_is_runout());

    REQUIRE_FALSE(PrinterDetector::apply_type_choice(&fresh.config(), "Elegoo Centauri Carbon",
                                                     api.hardware())
                      .empty());

    CHECK(cc1_sensor_is_runout());
}

// An install whose wizard finished and whose printer type is saved gets the preset's sensor
// block merged on the next discovery; the sensors must pick it up without a restart.
TEST_CASE_METHOD(StepFixture, "a migrated preset sensor block takes effect in the same session",
                 "[discovery_steps][preset][sensors]") {
    FreshInstallConfig fresh;
    discover_cc1_sensor_without_preset(helix::writable_hardware(api));
    REQUIRE_FALSE(cc1_sensor_is_runout());

    helix::Config& config = fresh.config();
    config.set<bool>(config.df() + "wizard_completed", true);
    config.set<std::string>(config.df() + helix::wizard::PRINTER_TYPE, "Elegoo Centauri Carbon");

    auto ctx = context(/*hw_changed=*/true);
    for (const DiscoveryStep& step : helix::discovery_core_steps()) {
        if (std::string(step.name) == "auto_detect_printer") {
            step.run(ctx);
        }
    }

    CHECK(cc1_sensor_is_runout());
}

TEST_CASE_METHOD(StepFixture, "the filament_temperatures step publishes the firmware's table",
                 "[discovery_steps][filament-temps]") {
    helix::filament_temps::clear_filament_temperatures();
    api.set_config_files({
        {"snapmaker/filament_para_standard_04.json",
         R"({"generic_PLA_generic_load_temp": 250, "generic_PLA_generic_unload_temp": 245})"},
        {"snapmaker/filament_para_standard_02.json", R"({"generic_PETG_generic_load_temp": 270})"},
        {"snapmaker/filament_para_standard_06.json", "{}"},
        {"snapmaker/filament_para_standard_08.json", "{}"},
        {"snapmaker/filament_para_high_flow_04.json", "{}"},
    });
    helix::writable_hardware(api).parse_objects(json::array({"extruder", "filament_parameters"}));

    auto ctx = context(/*hw_changed=*/true);
    bool found = false;
    for (const DiscoveryStep& step : helix::discovery_tail_steps()) {
        if (std::string(step.name) == "filament_temperatures") {
            found = true;
            step.run(ctx);
        }
    }
    REQUIRE(found);

    helix::SlotInfo pla;
    pla.brand = "Generic";
    pla.material = "PLA";
    auto t = helix::filament_temps::lookup_filament_temperatures(pla);
    REQUIRE(t.has_value());
    CHECK(t->load_c.value() == 250);
    CHECK(t->unload_c.value() == 245);
    helix::filament_temps::clear_filament_temperatures();
}

TEST_CASE_METHOD(StepFixture, "each connection's probe offers a pending companion restart again",
                 "[discovery_steps][plugin_feature]") {
    auto run_probe = [this]() {
        auto ctx = context(/*hw_changed=*/false);
        for (const DiscoveryStep& step : helix::discovery_core_steps()) {
            if (std::string(step.name) == "helix_plugin_check") {
                step.run(ctx);
            }
        }
        helix::ui::UpdateQueue::instance().drain();
    };
    ConfigRestartOfferScope offer_scope;
    auto& plugin = get_printer_state().plugin_status_state();
    helix::ScopedEnv installed("HELIX_MOCK_HELIX_PLUGIN", "1");
    helix::ScopedEnv repaired("HELIX_MOCK_COMPANION_RESTART", "1");

    run_probe();
    CHECK(plugin.take_restart_offer() == "mock: merged the SAVE_CONFIG block");
    CHECK(plugin.take_restart_offer().empty());
    // A second connection reads the same pending restart.
    run_probe();
    CHECK(plugin.take_restart_offer() == "mock: merged the SAVE_CONFIG block");
}

TEST_CASE_METHOD(StepFixture, "the plugin probe publishes the plugin's features map",
                 "[discovery_steps][plugin_feature]") {
    auto run_probe = [this]() {
        auto ctx = context(/*hw_changed=*/false);
        bool ran = false;
        for (const DiscoveryStep& step : helix::discovery_core_steps()) {
            if (std::string(step.name) == "helix_plugin_check") {
                step.run(ctx);
                ran = true;
            }
        }
        REQUIRE(ran);
        helix::ui::UpdateQueue::instance().drain();
    };
    const auto& plugin = get_printer_state().plugin_status_state();

    {
        helix::ScopedEnv installed("HELIX_MOCK_HELIX_PLUGIN", "1");
        run_probe();
    }
    // The installed subject is not initialised in this fixture, so read the map itself.
    REQUIRE(plugin.features().count("convert_3mf") == 1);
    CHECK(helix::plugin_feature_state(true, plugin.features(), "convert_3mf", 1) ==
          helix::PluginFeatureState::Ready);

    {
        helix::ScopedEnv absent("HELIX_MOCK_HELIX_PLUGIN", nullptr);
        run_probe();
    }
    CHECK(plugin.features().empty());
}

TEST_CASE_METHOD(
    StepFixture,
    "a manual probe at connect does not open Z calibration where its accept would land on a "
    "head's own offset",
    "[discovery_steps][per_head]") {
    auto& ps = get_printer_state();
    auto& panel = get_global_zoffset_cal_panel();
    panel.set_api(nullptr);
    lv_subject_set_int(ps.calibration_state().get_manual_probe_active_subject(), 1);
    // Per-head offsets on a firmware-managed strategy: Accept sends an absolute
    // SET_GCODE_OFFSET.
    ps.set_printer_type_sync("FlashForge Adventurer 5X");
    REQUIRE(ps.profile_state().z_offset_calibration_strategy() ==
            helix::ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);
    ps.profile_state().set_z_offset_per_head(true);
    struct Restore {
        ~Restore() {
            get_printer_state().set_printer_type_sync("");
            get_printer_state().profile_state().set_z_offset_per_head(false);
            lv_subject_set_int(
                get_printer_state().calibration_state().get_manual_probe_active_subject(), 0);
        }
    } restore;

    auto ctx = context(/*hw_changed=*/true);
    bool found = false;
    for (const DiscoveryStep& step : helix::discovery_tail_steps()) {
        if (std::string(step.name) == "manual_probe_autoopen") {
            found = true;
            step.run(ctx);
        }
    }
    REQUIRE(found);
    helix::ui::UpdateQueue::instance().drain();

    // Opening it hands the panel the discovery's API first.
    CHECK(ZOffsetCalibrationTestAccess::api(panel) == nullptr);
}

// The safety-limits step queues the configfile's travel before the work that reads it,
// so the thermal defaults are sized from the bed the configfile describes.
TEST_CASE_METHOD(StepFixture, "the safety-limits step sizes the thermal defaults from the travel",
                 "[discovery_steps][discovery_owner]") {
    constexpr float kUnset = 9.0f;
    auto& bed = ThermalRateManager::instance().get_model("heater_bed");
    bed.set_default_rate(kUnset);
    auto ctx = context(/*hw_changed=*/true);
    for (const DiscoveryStep& step : helix::discovery_core_steps()) {
        if (std::string(step.name) == "safety_limits") {
            step.run(ctx);
        }
    }
    // The configfile reply arrives on the mock's response thread.
    for (int i = 0; i < 200 && bed.best_rate() == kUnset; ++i) {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    const float x_max = get_printer_state().get_discovery().build_volume().x_max;
    REQUIRE(x_max > 0.0f);
    // An unknown bed size gets 1.2 s/C; every sized bed gets another rate.
    CHECK(bed.best_rate() != Catch::Approx(kUnset));
    CHECK(bed.best_rate() != Catch::Approx(1.2f));
}

// The set_hardware step hands discovery's tachometer map to the fan state, so a
// separately published RPM reaches the fan it measures, and its heater-fan map, so
// the active tool's hotend fan is the one its heater drives.
TEST_CASE_METHOD(StepFixture,
                 "set_hardware hands the tachometer and heater-fan maps to the fan state",
                 "[discovery_steps][fan_tach]") {
    snapshot.parse_objects(json::array(
        {"fan", "output_pin fan2", "fan_feedback", "heater_fan hotend_a", "heater_fan hotend_b"}));
    snapshot.set_fan_tachometers({{"fan_feedback", "fan2_speed", "fan"}});
    snapshot.set_heater_fans({{"heater_fan hotend_b", {"extruder1"}}});
    auto ctx = context(/*hw_changed=*/true);
    bool ran_step = false;
    for (const DiscoveryStep& step : helix::discovery_core_steps()) {
        if (std::string(step.name) == "set_hardware") {
            step.run(ctx);
            ran_step = true;
        }
    }
    REQUIRE(ran_step);

    auto& fans = get_printer_state().fan_state();
    get_printer_state().update_from_status({{"fan_feedback", {{"fan2_speed", 6857}}}});
    std::optional<int> part, pin2;
    for (const auto& fan : fans.get_fans()) {
        if (fan.object_name == "fan" || fan.object_name == "output_pin fan2") {
            (fan.object_name == "fan" ? part : pin2) = fan.rpm;
        }
    }
    CHECK(part == std::optional<int>(6857));
    CHECK_FALSE(pin2.has_value());

    fans.set_active_tool_fans("extruder1", "");
    CHECK(fans.classify_primary_fans().hotend == "heater_fan hotend_b");
    fans.set_active_tool_fans("", "");
    fans.set_heater_fans({});
}

TEST_CASE_METHOD(StepFixture, "a discovery points the display's sleep reports at its session",
                 "[discovery_steps][display_sleep_report]") {
    helix::PrinterState session;
    session.init_subjects(false);
    MoonrakerAPIMock session_api(client, session);
    auto run_tail = [&] {
        DiscoveryContext ctx{session_api, client,  session_api.hardware(),
                             snapshot,    status,  &prompter,
                             nullptr,     nullptr, 7,
                             true,        false};
        for (const DiscoveryStep& step : helix::discovery_tail_steps()) {
            if (std::string(step.name) == "chamber_light_sleep") {
                step.run(ctx);
            }
        }
    };
    REQUIRE_FALSE(helix::chamber_light_sleep_follows(session));
    run_tail();
    CHECK(helix::chamber_light_sleep_follows(session));

    // A rebuild makes new subjects; the next discovery follows them.
    session.deinit_subjects();
    session.init_subjects(false);
    CHECK_FALSE(helix::chamber_light_sleep_follows(session));
    run_tail();
    CHECK(helix::chamber_light_sleep_follows(session));
    session.deinit_subjects();
}

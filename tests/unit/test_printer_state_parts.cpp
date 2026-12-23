// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/discovery_of_objects.h"
#include "../test_helpers/printer_cache_registry_test_access.h"
#include "app_globals.h"
#include "capability_overrides.h"
#include "config.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "led/led_controller.h"
#include "printer_cache_registry.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_excluded_objects_state.h"
#include "printer_fan_state.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "standalone_dryer.h"
#include "status_dispatch.h"
#include "temperature_sensor_manager.h"
#include "test_helpers/fresh_printer_state.h"

#include <stdexcept>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::Capability;
using helix::PrinterCapabilitiesState;
using helix::PrinterDiscovery;
using helix::ui::UpdateQueue;
using json = nlohmann::json;
using namespace helix;
using helix::PrinterCacheRegistry;

// PrinterCapabilitiesState::set_hardware: the capability subjects the Printer
// Manager's chips bind, each set from discovery and cleared by a printer
// without it.

namespace {

WebcamInfo mjpeg(const std::string& name, const std::string& path) {
    WebcamInfo cam;
    cam.name = name;
    cam.service = "mjpegstreamer";
    cam.stream_url = path + "?action=stream";
    cam.snapshot_url = path + "?action=snapshot";
    return cam;
}
int cap(const PrinterCapabilitiesState& caps, Capability c) {
    return lv_subject_get_int(caps.subject(c));
}

PrinterDiscovery discovery_of(const json& objects, const json& config = json::object()) {
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    hw.parse_config_keys(config);
    return hw;
}

void apply(PrinterCapabilitiesState& caps, const PrinterDiscovery& hw) {
    CapabilityOverrides overrides;
    overrides.bind_hardware(hw);
    caps.set_hardware(hw, overrides);
}

} // namespace

TEST_CASE("set_hardware sets every capability subject, and a bare printer clears them",
          "[printer_capabilities][hardware]") {
    LVGLTestFixture fixture;
    PrinterCapabilitiesState caps;
    caps.init_subjects(false);
    const Capability flags[] = {
        Capability::HasQgl,           Capability::HasZTilt,     Capability::HasBedMesh,
        Capability::HasProbe,         Capability::HasHeaterBed, Capability::HasLed,
        Capability::HasAccelerometer, Capability::HasSpeaker,   Capability::HasFirmwareRetraction,
        Capability::HasTimelapse,     Capability::HasShakeTune, Capability::HasFanFeedback,
        Capability::HasLedEffects,    Capability::HasExtraFans};

    // Accelerometers are detected from the configfile, not the objects list.
    apply(caps, discovery_of(json{"quad_gantry_level", "z_tilt", "bed_mesh", "probe", "heater_bed",
                                  "neopixel led_strip", "firmware_retraction", "timelapse",
                                  "output_pin beeper", "fan", "fan_generic exhaust", "fan_feedback",
                                  "led_effect rainbow", "gcode_macro AXES_SHAPER_CALIBRATION"},
                             json{{"adxl345", json::object()}}));
    for (const Capability flag : flags) {
        CAPTURE(static_cast<int>(flag));
        CHECK(cap(caps, flag) == 1);
    }
    CHECK(caps.has_probe());
    CHECK(cap(caps, Capability::HasHeatSoak) == 0);

    apply(caps, discovery_of(json{"fan"}));
    for (const Capability flag : flags) {
        CAPTURE(static_cast<int>(flag));
        // Timelapse comes from Moonraker's component list too, so a discovery never clears it.
        CHECK(cap(caps, flag) == (flag == Capability::HasTimelapse ? 1 : 0));
    }
    caps.deinit_subjects();
}

TEST_CASE("set_hardware: speaker and extra-fan detection by object",
          "[printer_capabilities][hardware]") {
    LVGLTestFixture fixture;
    PrinterCapabilitiesState caps;
    caps.init_subjects(false);
    struct Row {
        json objects;
        Capability flag;
        int expected;
    };
    const Row rows[] = {
        {json{"output_pin beeper"}, Capability::HasSpeaker, 1},
        {json{"output_pin BUZZER"}, Capability::HasSpeaker, 1},
        // Z-Mod's AD5X beeper is an M300 macro with no output_pin object.
        {json{"gcode_macro M300"}, Capability::HasSpeaker, 1},
        {json{"gcode_macro M356"}, Capability::HasSpeaker, 0},
        // Extra fans are those the user controls besides part cooling.
        {json{"fan"}, Capability::HasExtraFans, 0},
        {json{"fan", "heater_fan hotend_fan", "controller_fan mcu_fan"}, Capability::HasExtraFans,
         0},
        {json{"fan_generic exhaust"}, Capability::HasExtraFans, 1},
    };
    for (const Row& row : rows) {
        CAPTURE(row.objects.dump());
        apply(caps, discovery_of(json::array()));
        apply(caps, discovery_of(row.objects));
        CHECK(cap(caps, row.flag) == row.expected);
    }
    caps.deinit_subjects();
}

TEST_CASE("enclosure top: set from status, cleared by every new printer",
          "[printer_capabilities][enclosure_top]") {
    LVGLTestFixture fixture;
    PrinterCapabilitiesState caps;
    // A report that lands before the subjects exist is kept.
    caps.set_enclosure_top_fitted(true);
    CHECK(caps.enclosure_top_fitted());
    caps.init_subjects(true);
    CHECK(lv_xml_get_subject(nullptr, "printer_enclosure_top_fitted") != nullptr);
    CHECK(cap(caps, Capability::EnclosureTopFitted) == 1);
    CHECK(caps.enclosure_top_fitted());

    // Another printer that also reports a top must not inherit this one's answer
    // before its own first frame.
    PrinterDiscovery reporting;
    reporting.parse_objects(json{"purifier", "fm175xx_reader"});
    CapabilityOverrides reporting_overrides;
    reporting_overrides.bind_hardware(reporting);
    caps.set_hardware(reporting, reporting_overrides);
    CHECK_FALSE(caps.enclosure_top_fitted());

    caps.set_enclosure_top_fitted(true);
    PrinterDiscovery bare;
    bare.parse_objects(json{"fan"});
    CapabilityOverrides bare_overrides;
    bare_overrides.bind_hardware(bare);
    caps.set_hardware(bare, bare_overrides);
    CHECK_FALSE(caps.enclosure_top_fitted());

    caps.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "PrinterCapabilitiesState::set_webcams keeps the list and "
                 "publishes the auto-pick",
                 "[capabilities][webcam][camera]") {
    UpdateQueue::instance().drain();
    PrinterCapabilitiesState caps;
    caps.init_subjects(false);

    std::vector<WebcamInfo> cams = {mjpeg("Nozzle", "/nozzle/"), mjpeg("Bed", "/bed/")};
    cams[0].unavailable_reason = "service not running: crowsnest (failed/failed)";
    cams[1].flip_vertical = true;
    cams[1].target_fps = 10;
    WebcamInfo local; // unnamed loopback probe result
    local.snapshot_url = "http://127.0.0.1:8080/?action=snapshot";
    cams.push_back(local);

    caps.set_webcams(cams);
    UpdateQueue::instance().drain();

    REQUIRE(caps.get_webcams().size() == 3);
    CHECK(caps.get_webcams()[0].name == "Nozzle");
    CHECK(caps.get_webcams()[0].unavailable_reason ==
          "service not running: crowsnest (failed/failed)");
    // The auto-pick skips the down camera and lands on Bed.
    CHECK(lv_subject_get_int(caps.subject(Capability::HasWebcam)) == 1);
    CHECK(caps.get_webcam_stream_url() == "/bed/?action=stream");
    CHECK(caps.get_webcam_snapshot_url() == "/bed/?action=snapshot");
    CHECK(caps.get_webcam_flip_vertical());
    CHECK_FALSE(caps.get_webcam_flip_horizontal());
    CHECK(caps.get_webcam_target_fps() == 10);
    // Two named entries; the loopback one has no name to pick.
    CHECK(lv_subject_get_int(caps.subject(Capability::WebcamCount)) == 2);

    // Nothing usable: the list is still there for a picker, the feed is gone.
    cams[1].unavailable_reason = "unreachable at http://10.0.0.5/?action=snapshot";
    cams.pop_back();
    caps.set_webcams(cams);
    UpdateQueue::instance().drain();
    CHECK(caps.get_webcams().size() == 2);
    CHECK(lv_subject_get_int(caps.subject(Capability::HasWebcam)) == 0);
    CHECK(caps.get_webcam_stream_url().empty());
    CHECK(lv_subject_get_int(caps.subject(Capability::WebcamCount)) == 2);

    caps.deinit_subjects();
}

namespace {

struct DispatchFixture : LVGLTestFixture {
    ~DispatchFixture() override {
        helix::led::LedController::instance().deinit();
        helix::ui::UpdateQueue::instance().drain_until_empty();
        auto* cfg = Config::get_instance();
        cfg->set(cfg->df() + "leds/auto_state/strips", nlohmann::json());
        cfg->set(cfg->df() + "leds/light_button_pending", nlohmann::json());
        cfg->set(cfg->df() + "leds/selected_strips", nlohmann::json());
        helix::sensors::TemperatureSensorManager::instance().discover({});
    }
};

} // namespace

// Every consumer of a status frame sees it: PrinterState's domains, the LED
// controller's strip-colour cache and the sensor managers.
TEST_CASE_METHOD(DispatchFixture, "dispatch_status_frame reaches every status consumer",
                 "[printer_state][dispatch]") {
    auto& ps = get_printer_state();
    ps.init_subjects(false);

    PrinterDiscovery discovery;
    discovery.parse_objects(nlohmann::json::array({"neopixel chamber"}));
    auto& led = helix::led::LedController::instance();
    led.deinit();
    led.init(nullptr, nullptr);
    led.discover_from_hardware(discovery);

    auto& sensors = helix::sensors::TemperatureSensorManager::instance();
    sensors.init_subjects();
    sensors.discover(helix::test::discovery_of({"temperature_sensor cabinet"}));

    auto& dryers = helix::standalone_dryer::StandaloneDryerRegistry::instance();
    dryers.on_discovery(helix::test::discovery_of({"ff_vds"}));

    const nlohmann::json status = {
        {"heater_bed", {{"temperature", 61.5}}},
        {"ff_vds", {{"chamber_a", {{"state", "idle"}, {"temperature", 52}}}}},
        {"neopixel chamber", {{"color_data", nlohmann::json::array({{0.2, 0.4, 0.6, 0.0}})}}},
        {"temperature_sensor cabinet", {{"temperature", 31.5}}}};
    StatusFrame frame;
    frame.status = &status;
    frame.eventtime = 10.0;

    dispatch_status_frame(frame, ps.network_state().klippy_epoch());
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(lv_subject_get_int(ps.temperature_state().get_bed_temp_subject()) == 615);

    auto color = led.native().get_strip_color("neopixel chamber");
    CHECK(color.r == Catch::Approx(0.2));
    CHECK(color.g == Catch::Approx(0.4));
    CHECK(color.b == Catch::Approx(0.6));

    auto cabinet = sensors.get_sensor_state("temperature_sensor cabinet");
    REQUIRE(cabinet.has_value());
    CHECK(cabinet->temperature == Catch::Approx(31.5f));

    const auto zones = dryers.environment_zones();
    REQUIRE_FALSE(zones.empty());
    CHECK(zones[0].env.temperature_c == Catch::Approx(52.0f));
    dryers.reset_printer_scope();
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

// A query response carries no notification, so it must reach the same consumers
// a notification does: the LED colour cache reads back STOP_LED_EFFECTS and a
// same-colour SET_LED only through this path.
TEST_CASE_METHOD(DispatchFixture, "an LED query response reaches the LED colour cache",
                 "[printer_state][dispatch][led]") {
    get_printer_state().init_subjects(false);

    PrinterDiscovery discovery;
    discovery.parse_objects(nlohmann::json::array({"neopixel chamber"}));
    auto& led = helix::led::LedController::instance();
    led.deinit();
    led.init(nullptr, nullptr);
    led.discover_from_hardware(discovery);

    helix::led::LedController::apply_query_response(
        nlohmann::json{{"result",
                        {{"status",
                          {{"neopixel chamber",
                            {{"color_data", nlohmann::json::array({{0.1, 0.5, 0.9, 0.0}})}}}}}}}});
    helix::ui::UpdateQueue::instance().drain_until_empty();

    auto color = led.native().get_strip_color("neopixel chamber");
    CHECK(color.r == Catch::Approx(0.1));
    CHECK(color.g == Catch::Approx(0.5));
    CHECK(color.b == Catch::Approx(0.9));
}

// PrinterCacheRegistry — the structural replacement for the single hardcoded
// clear_all_panel_configs() call that fixed #804. Components that memoize
// Config::df()-derived state self-register an invalidator; every active-printer
// change fires all of them.

namespace {

/// Registry entries are process-wide and persist by design, so every test starts
/// from an empty registry. Its registrations capture the test's locals and go
/// with it; the process singletons' entries come back.
class PrinterCacheRegistryFixture : public HelixTestFixture {
  public:
    ~PrinterCacheRegistryFixture() override {
        PrinterCacheRegistry::instance().clear();
    }

  private:
    helix::ScopedPrinterCacheRegistry scoped_registry_;
};

} // namespace

TEST_CASE_METHOD(
    PrinterCacheRegistryFixture,
    "PrinterCacheRegistry: entries fire in order, replace by name and owner, and leave",
    "[printer_cache_registry][core]") {
    auto& reg = PrinterCacheRegistry::instance();
    int first_owner = 0;
    int second_owner = 0;
    std::vector<std::string> fired;
    const auto record = [&fired](const char* tag) {
        return [&fired, tag]() { fired.emplace_back(tag); };
    };

    reg.register_invalidator("A", record("stale A"));
    reg.register_invalidator("B", record("B"));
    reg.register_invalidator("Shared", record("first"), &first_owner);
    reg.register_invalidator("Shared", record("second"), &second_owner);
    // init_subjects() runs again after a soft restart: replaced in place, not appended.
    reg.register_invalidator("A", record("A"));
    CHECK(reg.names() == std::vector<std::string>{"A", "B", "Shared", "Shared"});

    // Registrations survive: every printer switch drops the caches again.
    reg.invalidate_all();
    reg.invalidate_all();
    CHECK(fired ==
          std::vector<std::string>{"A", "B", "first", "second", "A", "B", "first", "second"});

    fired.clear();
    CHECK(reg.invalidate_one("B"));
    CHECK_FALSE(reg.invalidate_one("nope"));
    CHECK_FALSE(reg.invalidate_one(nullptr));
    CHECK(fired == std::vector<std::string>{"B"});
    CHECK(reg.count() == 4);

    // Unregistering runs nothing, and one owner leaving takes only its own entry.
    fired.clear();
    CHECK(reg.unregister("A"));
    CHECK_FALSE(reg.unregister("Shared"));
    CHECK(reg.unregister("Shared", &second_owner));
    CHECK_FALSE(reg.unregister("nope"));
    CHECK_FALSE(reg.unregister(nullptr));
    CHECK(fired.empty());
    reg.invalidate_all();
    CHECK(fired == std::vector<std::string>{"B", "first"});
}

TEST_CASE_METHOD(PrinterCacheRegistryFixture,
                 "PrinterCacheRegistry: a callback that registers during invalidate_all is safe",
                 "[printer_cache_registry][core]") {
    auto& reg = PrinterCacheRegistry::instance();

    int late_fired = 0;
    int tail_fired = 0;

    // Enough entries that a push_back into the vector being iterated would
    // reallocate and dangle the loop's iterators.
    reg.register_invalidator("re-registers", [&reg, &late_fired]() {
        reg.register_invalidator("late", [&late_fired]() { late_fired++; });
    });
    reg.register_invalidator("tail", [&tail_fired]() { tail_fired++; });

    REQUIRE_NOTHROW(reg.invalidate_all());

    // The new entry lands for NEXT time; the current pass still completes.
    REQUIRE(tail_fired == 1);
    REQUIRE(late_fired == 0);
    REQUIRE(reg.count() == 3);

    reg.invalidate_all();
    REQUIRE(late_fired == 1);
    REQUIRE(tail_fired == 2);
}

TEST_CASE_METHOD(PrinterCacheRegistryFixture,
                 "PrinterCacheRegistry: a PrinterState that dies without deinit leaves no "
                 "invalidator and spares another instance's",
                 "[printer_cache_registry][core][printer_state]") {
    auto& reg = PrinterCacheRegistry::instance();
    int survivor_fired = 0;
    int survivor_owner = 0;
    reg.register_invalidator(
        "PrinterState", [&survivor_fired]() { survivor_fired++; }, &survivor_owner);

    {
        // MockPrinter's shape: initialized, then destroyed with its subjects still up.
        helix::PrinterState state;
        state.init_subjects(false);
        REQUIRE(reg.count() == 2);
    }

    REQUIRE(reg.count() == 1);
    reg.invalidate_all();
    CHECK(survivor_fired == 1);
}

// exclude_object state is dropped when the active printer changes
//
// PrinterState outlives every printer switch, and a status frame refreshes exclude_object
// state only when it carries the object, so the switch itself clears it, through the
// PrinterCacheRegistry invalidator.

namespace {

/// Two objects with geometry, one of them excluded and one printing — the state a
/// printer mid-print leaves behind.
void seed_two_objects(helix::PrinterExcludedObjectsState& eo) {
    std::vector<helix::PrinterExcludedObjectsState::ObjectInfo> objects = {
        {"benchy", {100.0f, 100.0f}, {80.0f, 80.0f}, {120.0f, 120.0f}, {}, true, true},
        {"cube", {200.0f, 150.0f}, {180.0f, 130.0f}, {220.0f, 170.0f}, {}, true, true},
    };
    eo.set_defined_objects_with_geometry(objects);
    eo.set_excluded_objects({"benchy"});
    eo.set_current_object("cube");
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "switching printers clears every exclude_object field",
                 "[exclude_object][printer_switch]") {
    auto* eo = &state().excluded_objects_state();
    seed_two_objects(*eo);
    REQUIRE(eo->has_objects());
    REQUIRE(eo->get_object_geometry("benchy").has_value());
    auto defined_version = [eo] {
        return lv_subject_get_int(eo->get_defined_objects_version_subject());
    };
    auto excluded_version = [eo] {
        return lv_subject_get_int(eo->get_excluded_objects_version_subject());
    };
    const int defined_before = defined_version();
    const int excluded_before = excluded_version();

    // The real path PrinterSession::switch_printer() takes.
    helix::PrinterCacheRegistry::instance().invalidate_all();

    CHECK(eo->get_defined_objects().empty());
    CHECK(eo->get_excluded_objects().empty());
    CHECK(eo->get_current_object().empty());
    CHECK_FALSE(eo->has_objects());
    // Geometry is a separate map from the name list, and the map view draws from it.
    CHECK_FALSE(eo->get_object_geometry("benchy").has_value());
    CHECK_FALSE(eo->get_object_geometry("cube").has_value());
    // Without a version bump the map view keeps drawing the old objects.
    CHECK(defined_version() > defined_before);
    CHECK(excluded_version() > excluded_before);

    // A switch with nothing to clear wakes no observer.
    const int defined_after = defined_version();
    helix::PrinterCacheRegistry::instance().invalidate_all();
    CHECK(defined_version() == defined_after);
}

// What a re-run of init_fans() and a teardown do to PrinterFanState's
//        per-fan speed subjects, and to the observers on them.

namespace {

/// Records every value an observer on a subject is told.
struct SeenValues {
    std::vector<int> values;
    static void cb(lv_observer_t* obs, lv_subject_t* subj) {
        static_cast<SeenValues*>(lv_observer_get_user_data(obs))
            ->values.push_back(lv_subject_get_int(subj));
    }
};

lv_observer_t* watch(lv_subject_t* subject, SeenValues& seen) {
    return lv_subject_add_observer(subject, SeenValues::cb, &seen);
}

} // namespace

TEST_CASE_METHOD(FreshPrinterState,
                 "A fan that discovery drops releases its speed subject's observers at once",
                 "[fan][reinit][2044]") {
    state.fan_state().init_fans({"fan", "fan_generic aux"});
    SubjectLifetime aux_lifetime;
    lv_subject_t* aux = state.fan_state().get_fan_speed_subject("fan_generic aux", aux_lifetime);
    REQUIRE(aux != nullptr);
    SeenValues seen;
    lv_observer_t* observer = watch(aux, seen);
    REQUIRE(seen.values == std::vector<int>{0});

    state.fan_state().init_fans({"fan"});

    REQUIRE(state.fan_state().get_fan_speed_subject("fan_generic aux") == nullptr);
    REQUIRE(aux_lifetime);
    REQUIRE_FALSE(*aux_lifetime);
    // Before the update queue runs: an ObserverGuard reads a dead lifetime token
    // as "my observer is already freed".
    CHECK_FALSE(helix::subject_has_observer(aux, observer));
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(FreshPrinterState, "A rediscovered fan keeps its speed", "[fan][reinit][2044]") {
    state.fan_state().init_fans({"fan"});
    state.update_from_status({{"fan", {{"speed", 0.6}}}});
    // The subject is split from the fan's record, so only re-discovery can restore it
    lv_subject_set_int(state.fan_state().get_fan_speed_subject("fan"), 0);
    state.fan_state().init_fans({"fan"});
    CHECK(lv_subject_get_int(state.fan_state().get_fan_speed_subject("fan")) == 60);
}

TEST_CASE_METHOD(FreshPrinterState, "Fan teardown releases each speed subject's observers at once",
                 "[fan][reset][2044]") {
    state.fan_state().init_fans({"fan"});
    SubjectLifetime fan_lifetime;
    lv_subject_t* fan = state.fan_state().get_fan_speed_subject("fan", fan_lifetime);
    REQUIRE(fan != nullptr);
    SeenValues seen;
    lv_observer_t* observer = watch(fan, seen);

    state.deinit_subjects();

    REQUIRE(state.fan_state().get_fan_speed_subject("fan") == nullptr);
    REQUIRE(fan_lifetime);
    REQUIRE_FALSE(*fan_lifetime);
    CHECK_FALSE(helix::subject_has_observer(fan, observer));
    helix::ui::UpdateQueue::instance().drain();
}

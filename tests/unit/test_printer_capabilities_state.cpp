// SPDX-License-Identifier: GPL-3.0-or-later
//
// PrinterCapabilitiesState::set_hardware: the capability subjects the Printer
// Manager's chips bind, each set from discovery and cleared by a printer
// without it.

#include "../lvgl_test_fixture.h"
#include "capability_overrides.h"
#include "core/update_queue.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::Capability;
using helix::PrinterCapabilitiesState;
using helix::PrinterDiscovery;
using json = nlohmann::json;

namespace {

int cap(const PrinterCapabilitiesState& caps, Capability c) {
    return lv_subject_get_int(caps.subject(c));
}

} // namespace

namespace {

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

TEST_CASE("set_hardware: a user override beats discovery", "[printer_capabilities]") {
    LVGLTestFixture fixture;
    PrinterCapabilitiesState caps;
    caps.init_subjects(false);
    struct Row {
        json objects;
        const char* name;
        OverrideState state;
        Capability flag;
        int detected;
        int overridden;
    };
    const Row rows[] = {
        {json{"fan"}, capability::HEAT_SOAK, OverrideState::ENABLE, Capability::HasHeatSoak, 0, 1},
        {json{"led chamber_light"}, capability::LED, OverrideState::DISABLE, Capability::HasLed, 1,
         0},
        {json{"fan"}, capability::LED, OverrideState::ENABLE, Capability::HasLed, 0, 1},
    };
    for (const Row& row : rows) {
        CAPTURE(row.name, row.detected);
        const PrinterDiscovery hw = discovery_of(row.objects);
        CapabilityOverrides overrides;
        overrides.bind_hardware(hw);
        caps.set_hardware(hw, overrides);
        CHECK(cap(caps, row.flag) == row.detected);
        overrides.set_override(row.name, row.state);
        caps.set_hardware(hw, overrides);
        CHECK(cap(caps, row.flag) == row.overridden);
    }
    caps.deinit_subjects();
}

TEST_CASE("set_hardware bumps the hardware generation", "[printer_capabilities]") {
    LVGLTestFixture fixture;
    PrinterCapabilitiesState caps;
    caps.init_subjects(false);
    PrinterDiscovery hw;
    CapabilityOverrides overrides;
    overrides.bind_hardware(hw);
    const int before = cap(caps, Capability::HardwareGeneration);
    caps.set_hardware(hw, overrides);
    CHECK(cap(caps, Capability::HardwareGeneration) == before + 1);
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

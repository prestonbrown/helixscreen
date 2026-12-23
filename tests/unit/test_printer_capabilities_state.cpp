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
using helix::ui::UpdateQueue;
using json = nlohmann::json;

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

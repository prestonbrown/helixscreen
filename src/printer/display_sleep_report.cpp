// SPDX-License-Identifier: GPL-3.0-or-later

#include "display_sleep_report.h"

#include "printer_discovery.h"

#include <algorithm>
#include <utility>

namespace helix::display_report {

namespace {

/// One firmware that acts on the screen's sleep state.
struct Provider {
    const char* name;
    bool (*detect)(const PrinterDiscovery& hw);
    const char* sleep_gcode;
    const char* wake_gcode;
};

bool has_object_prefix(const PrinterDiscovery& hw, const char* prefix) {
    const auto& objects = hw.printer_objects();
    return std::any_of(objects.begin(), objects.end(),
                       [prefix](const std::string& o) { return o.rfind(prefix, 0) == 0; });
}

// QIDI stock firmware (Q2 and its siblings). gcode_macro SMART_STATUS stores the
// screen state and raises the "ui:sleep" event. Two modules listen: smart_output_pin's
// caselight switches the chamber light off on SCREEN=0 unless a print needs it (AI
// detection or timelapse), and on with SCREEN=1; neopixel switches the status strip
// off on SCREEN=0 while idle. Both leave the light alone in QIDI's manual light mode.
// The macro alone is not enough: without smart_output_pin nothing listens.
bool detect_qidi_smart_status(const PrinterDiscovery& hw) {
    return hw.has_macro("SMART_STATUS") && has_object_prefix(hw, "smart_output_pin ");
}

const Provider kProviders[] = {
    {"QIDI SMART_STATUS", detect_qidi_smart_status, "SMART_STATUS SCREEN=0",
     "SMART_STATUS SCREEN=1"},
};

const Provider* match(const PrinterDiscovery& hw) {
    for (const auto& p : kProviders) {
        if (p.detect(hw)) {
            return &p;
        }
    }
    return nullptr;
}

} // namespace

std::string sleep_gcode(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p != nullptr ? p->sleep_gcode : "";
}

std::string wake_gcode(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p != nullptr ? p->wake_gcode : "";
}

std::string provider_name(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p != nullptr ? p->name : "";
}

SleepReporter::SleepReporter(Ports ports) : ports_(std::move(ports)) {}

void SleepReporter::on_display_sleep(bool sleeping) {
    if (!sleeping && !sleep_reported_) {
        return;
    }
    sleep_reported_ = false;
    const std::string gcode = ports_.gcode(sleeping);
    if (gcode.empty()) {
        return;
    }
    const bool sent = ports_.send(gcode);
    sleep_reported_ = sleeping && sent;
}

} // namespace helix::display_report

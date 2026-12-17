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
    display_asleep_ = sleeping;
    if (!sleeping) {
        report_wake();
        return;
    }
    if (firmware_dark_ || ports_.printer_busy() || ports_.light_off() || !ports_.klippy_ready()) {
        return;
    }
    const std::string gcode = ports_.gcode(true);
    if (!gcode.empty() && ports_.send(gcode)) {
        firmware_dark_ = true;
    }
}

void SleepReporter::on_printer_ready() {
    if (!display_asleep_) {
        report_wake();
    }
}

void SleepReporter::on_printer_changed(const std::string& printer_id) {
    if (printer_id != printer_id_) {
        firmware_dark_ = false;
        printer_id_ = printer_id;
    }
}

void SleepReporter::report_wake() {
    if (!firmware_dark_ || !ports_.klippy_ready()) {
        return;
    }
    const std::string gcode = ports_.gcode(false);
    // No wake G-code yet: discovery has not named the printer's firmware. The wake
    // stays owed until it has.
    if (!gcode.empty() && ports_.send(gcode)) {
        firmware_dark_ = false;
    }
}

} // namespace helix::display_report

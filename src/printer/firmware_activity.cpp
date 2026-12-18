// SPDX-License-Identifier: GPL-3.0-or-later

#include "firmware_activity.h"

#include "json_utils.h"
#include "printer_discovery.h"
#include "translation_loader.h"

#include <algorithm>
#include <vector>

#include "hv/json.hpp"

namespace helix::firmware_activity {
namespace {

/// One value of a firmware's integer machine state.
struct StateRow {
    int value;
    Activity activity;
};

/// One firmware that reports a machine state.
struct Provider {
    const char* name;
    /// Status object and integer field carrying the state.
    const char* status_object;
    const char* state_field;
    /// Objects only this firmware publishes; at least one must be present
    /// beside status_object.
    std::vector<const char*> markers;
    /// The values that mean busy. Any value not listed is idle or is shown
    /// elsewhere (a print, filament loading, a fault).
    std::vector<StateRow> states;
};

// Snapmaker U1: klippy/extras/machine_state_manager.py, MachineMainState.
// PRINTING (1) is the print job's; AUTO_LOAD, AUTO_UNLOAD and MANUAL_LOAD
// (9-11) are the filament system's, which shows its own progress; ABNORMAL (7)
// is reported through its fault codes. The offset, screws, park point and
// homing calibrations are stepped through by a screen, so they hold nothing.
// A state holds motion only when the firmware itself returns to IDLE at the
// end. BED_LEVELING (set by BED_MESH_CALIBRATE_PREPARE) and FLOW_CALIBRATION
// wait for a screen to send EXIT_TO_IDLE, and a client that never sends it
// would leave every motion control disabled.
const std::vector<Provider>& providers() {
    static const std::vector<Provider> kProviders = {
        {"Snapmaker U1",
         "machine_state_manager",
         "main_state",
         {"fm175xx_reader", "defect_detection", "filament_entangle_detect"},
         {
             {2, {TR_NOOP("Calibrating toolhead offsets"), false}},
             {3, {TR_NOOP("Leveling the bed"), false}},
             {4, {TR_NOOP("Calibrating extrusion flow"), false}},
             {5, {TR_NOOP("Calibrating input shaper"), true}},
             {6, {TR_NOOP("Updating firmware"), true}},
             {8, {TR_NOOP("Adjusting bed screws"), false}},
             {12, {TR_NOOP("Calibrating toolhead park positions"), false}},
             {13, {TR_NOOP("Calibrating homing"), false}},
             {14, {TR_NOOP("Calibrating motor vibration compensation"), true}},
         }},
    };
    return kProviders;
}

const Provider* provider_for(const PrinterDiscovery& hw) {
    const auto& objects = hw.printer_objects();
    auto has = [&objects](const char* name) {
        return std::find(objects.begin(), objects.end(), name) != objects.end();
    };
    for (const auto& p : providers()) {
        if (has(p.status_object) && std::any_of(p.markers.begin(), p.markers.end(), has)) {
            return &p;
        }
    }
    return nullptr;
}

} // namespace

nlohmann::json required_status_objects(const PrinterDiscovery& hw) {
    nlohmann::json objects = nlohmann::json::object();
    if (const Provider* p = provider_for(hw)) {
        objects[p->status_object] = nlohmann::json::array({p->state_field});
    }
    return objects;
}

std::optional<Activity> from_status(const PrinterDiscovery& hw, const nlohmann::json& status) {
    const Provider* p = provider_for(hw);
    if (!p) {
        return std::nullopt;
    }
    const auto* obj = json_util::find_member(status, p->status_object);
    if (!obj) {
        return std::nullopt;
    }
    const auto state = json_util::read_field<int>(*obj, p->state_field);
    if (!state) {
        return std::nullopt;
    }
    for (const auto& row : p->states) {
        if (row.value == *state) {
            return row.activity;
        }
    }
    return Activity{};
}

} // namespace helix::firmware_activity

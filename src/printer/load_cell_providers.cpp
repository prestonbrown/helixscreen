// SPDX-License-Identifier: GPL-3.0-or-later

// One row per firmware that calibrates a load cell. The only file that knows where each one
// reports it.

#include "json_utils.h"
#include "load_cell_calibration.h"
#include "printer_discovery.h"

#if !defined(HELIX_PLATFORM_ESP32)
#include "load_cell_klipper.h"
#endif

#include <algorithm>

#include "hv/json.hpp"

namespace helix::load_cell {

namespace {

struct Provider {
    /// The status object that marks the firmware and reports the load cell.
    const char* object;
    /// Its boolean field: calibrated or not.
    const char* calibrated;
    /// A field holding one tare count, or a list with one per channel; null for none.
    const char* tare;
    /// The weight to fetch, and the one for a sensor read channel by channel.
    int grams;
    int grams_per_channel;
#if !defined(HELIX_PLATFORM_ESP32)
    std::unique_ptr<LoadCellSession> (*make)();
#endif
};

constexpr Provider kProviders[] = {
    // Klipper and Kalico. A list of tare counts cannot be written for it, so its own minimum
    // of 1% of the sensor's range holds: 3.1 kg on the 300 kg cells under a bed.
    {"load_cell_probe", "is_calibrated", "reference_tare_counts", 1000, 3500,
#if !defined(HELIX_PLATFORM_ESP32)
     []() -> std::unique_ptr<LoadCellSession> {
         return std::make_unique<klipper::KlipperSession>();
     }
#endif
    },
};

const Provider* provider_of(const PrinterDiscovery& hw) {
    const auto& all = hw.printer_objects();
    for (const auto& p : kProviders) {
        if (std::find(all.begin(), all.end(), p.object) != all.end()) {
            return &p;
        }
    }
    return nullptr;
}

} // namespace

nlohmann::json required_status_objects(const PrinterDiscovery& hw) {
    nlohmann::json objects = nlohmann::json::object();
    if (const Provider* p = provider_of(hw)) {
        objects[p->object] = json_util::string_array({p->calibrated});
    }
    return objects;
}

nlohmann::json all_status_objects() {
    nlohmann::json objects = nlohmann::json::object();
    for (const auto& p : kProviders) {
        objects[p.object] = nullptr;
    }
    return objects;
}

std::optional<bool> read_calibrated(const nlohmann::json& status) {
    for (const auto& p : kProviders) {
        if (const auto* cell = json_util::find_member(status, p.object)) {
            if (const auto calibrated = json_util::read_field<bool>(*cell, p.calibrated)) {
                return calibrated;
            }
        }
    }
    return std::nullopt;
}

int suggested_grams(const nlohmann::json& status) {
    for (const auto& p : kProviders) {
        if (const auto* cell = json_util::find_member(status, p.object)) {
            const auto* tare = p.tare ? json_util::find_member(*cell, p.tare) : nullptr;
            return tare && tare->is_array() ? p.grams_per_channel : p.grams;
        }
    }
    return 0;
}

std::unique_ptr<LoadCellSession> make_session(const PrinterDiscovery& hw) {
#if !defined(HELIX_PLATFORM_ESP32)
    if (const Provider* p = provider_of(hw)) {
        return p->make();
    }
#else
    (void)hw;
#endif
    return nullptr;
}

} // namespace helix::load_cell

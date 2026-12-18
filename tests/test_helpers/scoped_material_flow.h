// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A material settings store with no overrides, for cases that set a max
// volumetric flow limit and read what resolves from it. Resets on exit.

#include "app_globals.h"
#include "config.h"
#include "filament_database.h"
#include "material_settings_manager.h"
#include "material_settings_manager_test_access.h"
#include "max_flow.h"
#include "printer_discovery.h"
#include "printer_state.h"

#include <string>

namespace helix::test {

class ScopedMaterialFlow {
  public:
    ScopedMaterialFlow() {
        reset();
        Config::get_instance();
        MaterialSettingsManager::instance().init();
    }
    ~ScopedMaterialFlow() {
        max_flow::set_hotend_cap(0, 0.0f);
        reset();
    }
    ScopedMaterialFlow(const ScopedMaterialFlow&) = delete;
    ScopedMaterialFlow& operator=(const ScopedMaterialFlow&) = delete;

    /// The user's limit for @p material, mm³/s.
    void user_limit(const std::string& material, float mm3_s) {
        filament::MaterialOverride ovr;
        ovr.max_flow_mm3_s = mm3_s;
        MaterialSettingsManager::instance().set_override(material, ovr);
    }

  private:
    static void reset() {
        TestAccess::reset(MaterialSettingsManager::instance());
        filament::reload_materials();
    }
};

/// The printer reports a @p diameter_mm filament for the scope; set_hardware()
/// needs the printer state's subjects.
class ScopedFilamentDiameter {
  public:
    explicit ScopedFilamentDiameter(float diameter_mm) {
        PrinterDiscovery hw;
        hw.parse_extruder_dimensions(
            nlohmann::json{{"extruder", {{"filament_diameter", diameter_mm}}}});
        get_printer_state().set_hardware(std::move(hw));
    }
    ~ScopedFilamentDiameter() {
        get_printer_state().set_hardware(PrinterDiscovery{});
    }
    ScopedFilamentDiameter(const ScopedFilamentDiameter&) = delete;
    ScopedFilamentDiameter& operator=(const ScopedFilamentDiameter&) = delete;
};

} // namespace helix::test

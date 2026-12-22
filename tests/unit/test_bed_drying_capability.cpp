// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// printer_is_enclosed and printer_can_bed_dry, resolved from the printer database, the
// enclosure override, the heated bed and the Z travel (#1730).

#include "../lvgl_test_fixture.h"
#include "core/update_queue.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "settings_manager.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using bed_drying::EnclosureStyle;

namespace {

struct CapabilityFixture : public LVGLTestFixture {
    PrinterState state;

    CapabilityFixture() {
        SettingsManager::instance().init_subjects();
        state.init_subjects(false);
        SettingsManager::instance().set_enclosure_style(EnclosureStyle::AUTO);
        PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json{"extruder", "heater_bed"});
        state.set_hardware(hw);
        z_travel(250);
    }

    ~CapabilityFixture() override {
        SettingsManager::instance().set_enclosure_style(EnclosureStyle::AUTO);
        ui::UpdateQueue::instance().drain_until_empty();
    }

    void z_travel(double z_max) {
        state.update_from_status(
            {{"toolhead",
              {{"axis_minimum", {0, 0, 0, 0}}, {"axis_maximum", {250, 250, z_max, 0}}}}});
        ui::UpdateQueue::instance().drain_until_empty();
    }

    int enclosed() {
        return lv_subject_get_int(state.capabilities_state().subject(Capability::IsEnclosed));
    }
    int can_dry() {
        return lv_subject_get_int(state.capabilities_state().subject(Capability::CanBedDry));
    }
};

} // namespace

TEST_CASE_METHOD(CapabilityFixture, "bed drying needs an enclosure, a heated bed and Z travel",
                 "[bed_drying][1730]") {
    auto override_style = [&](EnclosureStyle style) {
        SettingsManager::instance().set_enclosure_style(style);
        state.refresh_bed_drying_capability(); // the setter refreshes the app's global state
    };
    state.set_printer_type_sync("Creality K1");
    CHECK(enclosed() == 1);
    CHECK(can_dry() == 1);
    z_travel(120);
    CHECK(can_dry() == 0);
    z_travel(250);
    override_style(EnclosureStyle::OPEN);
    CHECK(enclosed() == 0);
    CHECK(can_dry() == 0);

    override_style(EnclosureStyle::AUTO);
    state.set_printer_type_sync("Creality Ender 3");
    CHECK(enclosed() == 0);
    CHECK(can_dry() == 0);
    override_style(EnclosureStyle::ENCLOSED);
    CHECK(enclosed() == 1);
    CHECK(can_dry() == 1);
}

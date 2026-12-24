// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_chamber_dryer_modal.h"
#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "app_globals.h"
#include "chamber_heater_backend.h"
#include "dryer_summary.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "printer_state.h"
#include "temperature_controller.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::printer::EnvironmentZone;
using helix::printer::ZoneDryingState;

namespace {

EnvironmentZone box(int unit, const char* label, bool dryer, bool active = false, int remaining = 0,
                    int duration = 0, float rh = -1.0f) {
    EnvironmentZone z;
    z.id = std::string("unit-") + std::to_string(unit);
    z.label = label;
    z.unit_index = unit;
    z.dryer.supported = dryer;
    z.dryer.active = active;
    z.dryer.remaining_min = remaining;
    z.dryer.duration_min = duration;
    z.dryer.target_temp_c = 55.0f;
    z.state = active ? ZoneDryingState::Active : ZoneDryingState::Idle;
    if (rh >= 0.0f) {
        z.env.has_humidity = true;
        z.env.humidity_pct = rh;
        z.env.temperature_c = 24.0f;
    }
    return z;
}

// One chamber of a standalone dryer: its unit_index is a registry handle.
EnvironmentZone standalone_zone(int handle, const char* device, const char* zone_id,
                                const char* label, bool active = false) {
    EnvironmentZone z;
    z.id = std::string("sd/native/") + device + "/" + zone_id;
    z.label = label;
    z.host = printer::ZoneHostKind::Standalone;
    z.device_id = device;
    z.device_label = "Flashforge VDS";
    z.unit_index = handle;
    z.dryer.supported = true;
    z.dryer.active = active;
    z.state = active ? ZoneDryingState::Active : ZoneDryingState::Idle;
    return z;
}

} // namespace

TEST_CASE("dryer summary: zones over one unit dryer make one row", "[dryer][summary]") {
    DryerSummaryInput in;
    in.zones = {box(0, "", true, true, 30, 60), box(0, "", true, true, 30, 60), box(1, "", true)};
    const DryerSummary s = summarize_dryers(in);
    CHECK(s.sources.size() == 2);
    CHECK(s.drying_count == 1);
}

TEST_CASE("dryer summary: the primary source ends first", "[dryer][summary]") {
    DryerSummaryInput in;
    in.zones = {box(0, "A", true, true, 120, 240), box(1, "B", true, true, 20, 240),
                box(2, "C", true, true, -1, 240), box(3, "D", true)};
    const DryerSummary s = summarize_dryers(in);
    REQUIRE(primary_source(s) != nullptr);
    CHECK(primary_source(s)->name == "B");

    DryerSummaryInput none;
    none.zones = {box(0, "A", true)};
    const DryerSummary idle = summarize_dryers(none);
    CHECK(primary_source(idle) == nullptr);
}

TEST_CASE("dryer summary: a tap on a row or the tile opens that source's screen",
          "[dryer][summary][tap][standalone]") {
    DryerSource src;
    src.unit_index = 3;
    CHECK(tap_for_source(src).target == DryerTapTarget::Environment);
    CHECK(tap_for_source(src).unit_index == 3);
    src.kind = DryerSourceKind::Chamber;
    CHECK(tap_for_source(src).target == DryerTapTarget::ChamberModal);
    src.kind = DryerSourceKind::Bed;
    CHECK(tap_for_source(src).target == DryerTapTarget::BedModal);

    struct Row {
        const char* name;
        std::vector<EnvironmentZone> zones;
        bool chamber;
        bool chamber_drying; ///< 30 of 60 minutes left
        bool bed;
        DryerTapTarget target;
        int unit;
        printer::ZoneHostKind host;
    };
    using T = DryerTapTarget;
    constexpr auto kSystem = printer::ZoneHostKind::FilamentSystem;
    constexpr auto kAlone = printer::ZoneHostKind::Standalone;
    const Row rows[] = {
        {"nothing", {}, false, false, false, T::None, -1, kSystem},
        {"bed only", {}, false, false, true, T::BedModal, -1, kSystem},
        {"chamber before bed", {}, true, false, true, T::ChamberModal, -1, kSystem},
        {"box ending before the chamber",
         {box(2, "A", true), box(5, "B", true, true, 20, 60)},
         true,
         true,
         true,
         T::Environment,
         5,
         kSystem},
        {"idle boxes take the first",
         {box(2, "A", true), box(5, "B", true)},
         true,
         false,
         true,
         T::Environment,
         2,
         kSystem},
        {"standalone",
         {standalone_zone(9, "vds", "b", "Chamber B", true)},
         false,
         false,
         false,
         T::Environment,
         9,
         kAlone},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        DryerSummaryInput in;
        in.zones = row.zones;
        if (row.chamber_drying) {
            in.chamber = {true, true, 30, 60, 40, 55};
        }
        in.chamber.available = row.chamber;
        in.bed.available = row.bed;
        const DryerTap tap = tap_for_tile(summarize_dryers(in));
        CHECK(tap.target == row.target);
        if (row.target == T::Environment) {
            CHECK(tap.unit_index == row.unit);
            CHECK(tap.host == row.host);
        }
    }
}

TEST_CASE("dryer summary: standalone zones are Box sources carrying their host",
          "[dryer][summary][standalone]") {
    DryerSummaryInput in;
    in.zones = {standalone_zone(4, "vds", "a", "Chamber A"),
                standalone_zone(5, "vds", "b", "Chamber B", true)};
    const DryerSummary s = summarize_dryers(in);
    REQUIRE(s.sources.size() == 2);
    for (const auto& src : s.sources) {
        CHECK(src.kind == DryerSourceKind::Box);
        CHECK(src.host == printer::ZoneHostKind::Standalone);
    }
    CHECK(s.sources[0].unit_index == 4);
    CHECK(s.sources[1].unit_index == 5);
    // A dryer with several chambers names each by device and chamber, with one by device.
    CHECK(s.sources[0].name == "Flashforge VDS Chamber A");
    CHECK(s.sources[1].name == "Flashforge VDS Chamber B");

    in.zones = {standalone_zone(7, "vds", "a", "Chamber A")};
    REQUIRE(summarize_dryers(in).sources.size() == 1);
    CHECK(summarize_dryers(in).sources[0].name == "Flashforge VDS");
}

using helix::ui::ChamberDryerModal;

TEST_CASE_METHOD(LVGLUITestFixture, "chamber dryer modal starts the chosen preset",
                 "[chamber][dryer][modal][1299]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    MoonrakerAPI api(client, state());
    helix::TemperatureController controller(state(), &api);
    state().set_klippy_state_sync(helix::KlippyState::READY);
    helix::PanelWidgetManager::instance().register_shared_resource<helix::TemperatureController>(
        &controller);

    SECTION("no dryer, no modal") {
        controller.set_chamber_dryer(helix::chamber::backend_by_id("dragonbreath"), true);
        CHECK_FALSE(ChamberDryerModal::show_owned());
    }

    SECTION("Start sends the first preset and heats the bed") {
        controller.set_chamber_dryer(helix::chamber::backend_by_id("panda_breath"), true);
        REQUIRE(ChamberDryerModal::show_owned());
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        CHECK(ModalStack::instance().top_component_name() == "chamber_dryer_modal");

        const auto presets = helix::get_default_drying_presets();
        REQUIRE_FALSE(presets.empty());
        lv_obj_t* dropdown = lv_obj_find_by_name(dialog, "preset_dropdown");
        REQUIRE(dropdown != nullptr);
        CHECK(lv_dropdown_get_option_count(dropdown) == presets.size());
        char first[64] = {};
        lv_dropdown_set_selected(dropdown, 0);
        lv_dropdown_get_selected_str(dropdown, first, sizeof(first));
        const helix::DryerInfo dryer = controller.chamber_dryer();
        CHECK(std::string(first) == ChamberDryerModal::preset_label(presets[0], dryer));

        lv_obj_t* bed_label = lv_obj_find_by_name(dialog, "bed_assist_label");
        REQUIRE(bed_label != nullptr);
        CHECK(std::string(lv_label_get_text(bed_label)).find("70") != std::string::npos);

        client.clear_gcode_script_history();
        lv_obj_t* start = lv_obj_find_by_name(dialog, "btn_primary");
        REQUIRE(start != nullptr);
        lv_obj_send_event(start, LV_EVENT_CLICKED, nullptr);
        process_lvgl(50);

        const auto& history = client.gcode_script_history();
        const std::string expected_start =
            helix::chamber::backend_by_id("panda_breath")
                ->dryer_start_gcode(dryer.clamp_temp(presets[0].temp_c),
                                    dryer.clamp_duration(presets[0].duration_min));
        CHECK(std::count(history.begin(), history.end(), expected_start) == 1);
        CHECK(std::count(history.begin(), history.end(),
                         "SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=70") == 1);
    }

    SECTION("bed assist switched off heats nothing but the dryer") {
        controller.set_chamber_dryer(helix::chamber::backend_by_id("panda_breath"), true);
        REQUIRE(ChamberDryerModal::show_owned());
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        lv_obj_t* bed_switch = lv_obj_find_by_name(dialog, "bed_assist_switch");
        REQUIRE(bed_switch != nullptr);
        CHECK(lv_obj_has_state(bed_switch, LV_STATE_CHECKED));
        lv_obj_remove_state(bed_switch, LV_STATE_CHECKED);

        client.clear_gcode_script_history();
        lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_primary"), LV_EVENT_CLICKED, nullptr);
        process_lvgl(50);
        const auto& history = client.gcode_script_history();
        CHECK(std::count_if(history.begin(), history.end(), [](const std::string& line) {
                  return line.rfind("PANDA_BREATH_DRY_START", 0) == 0;
              }) == 1);
        CHECK(std::none_of(history.begin(), history.end(), [](const std::string& line) {
            return line.find("heater_bed") != std::string::npos;
        }));
    }

    ModalStack::instance().clear();
    process_lvgl(50);
    helix::PanelWidgetManager::instance().register_shared_resource<helix::TemperatureController>(
        std::shared_ptr<helix::TemperatureController>{});
}

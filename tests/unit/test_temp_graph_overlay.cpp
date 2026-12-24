// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_manager.h"
#include "ui_overlay_temp_graph.h"
#include "ui_swatch.h"
#include "ui_temperature_utils.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/discovery_of_objects.h"
#include "../test_helpers/scoped_moonraker_api.h"
#include "../test_helpers/temp_graph_overlay_test_access.h"
#include "ams_state.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "filament_catalog.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "material_settings_manager.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "preset_materials.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "target_tool.h"
#include "temp_graph_controller.h"
#include "temperature_controller.h"
#include "temperature_sensor_manager.h"
#include "temperature_service.h"
#include "theme_manager.h"
#include "tool_state.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

class TempGraphHeatFixture : public LVGLUITestFixture {
  protected:
    TempGraphHeatFixture() {
        for (auto& p : panels_)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels_.data());
        helix::AmsState::instance().init_subjects(true);
        // The preset subjects the buttons' names and marks follow, as the app
        // brings them up.
        helix::presets::init_subjects();
    }
    ~TempGraphHeatFixture() override {
        lv_subject_set_int(helix::AmsState::instance().get_nozzle_heat_blocked_subject(), 0);
        StaticPanelRegistry::instance().destroy_all();
        settle();
    }
    void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }
    std::array<lv_obj_t*, kUiPanelCount> panels_{};
};

void collect_named(lv_obj_t* root, const std::vector<std::string>& names,
                   std::vector<lv_obj_t*>& out) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); ++i) {
        lv_obj_t* child = lv_obj_get_child(root, static_cast<int32_t>(i));
        const char* name = lv_obj_get_name(child);
        if (name && std::find(names.begin(), names.end(), name) != names.end()) {
            out.push_back(child);
        }
        collect_named(child, names, out);
    }
}

class TempGraphSwatchFixture : public LVGLUITestFixture {
  protected:
    TempGraphSwatchFixture() {
        for (auto& p : panels_)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels_.data());
    }

    ~TempGraphSwatchFixture() override {
        StaticPanelRegistry::instance().destroy_all();
        settle();
    }

    void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    std::array<lv_obj_t*, kUiPanelCount> panels_{};
};

} // namespace

// Tool pick: the card mirrors the picked extruder, and nozzle sends reach it
//
// The static XML callbacks resolve the GLOBAL overlay, and repoint_nozzle_card
// needs no widget tree, so these cases wire the real overlay object against a
// per-fixture printer state and drive the same private entry points the XML
// event path uses.

/// Per-fixture printer state wired to a mock client, mirroring
/// ControllerFixture in test_temperature_controller.cpp: the gcode history is
/// what proves WHICH extruder received a target.
class TempGraphOverlayPickFixture : public LVGLTestFixture {
  public:
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    // Before the members below: TemperatureService observes the state's subjects
    // as it is constructed.
    bool state_subjects_up_ = (state.init_subjects(false), true);
    MoonrakerAPI api{client, state};
    std::shared_ptr<helix::TemperatureController> controller_{
        std::make_shared<helix::TemperatureController>(state, &api)};
    TemperatureService service{state, &api};
    // A material preset's macro goes through the rule every preset uses, which
    // sends through the process-wide API.
    ScopedMoonrakerApi scoped_api_{&api};

    TempGraphOverlayPickFixture() {
        service.set_controller(controller_.get());
        // execute_gcode gates on klippy state; the subject defaults to SHUTDOWN.
        state.set_klippy_state_sync(helix::KlippyState::READY);
    }

    ~TempGraphOverlayPickFixture() override {
        helix::ui::UpdateQueue::instance().drain();
        service.set_controller(nullptr);
    }

    /// Two tools at different temperatures, so which one the card mirrors and
    /// which one receives a send are both observable. Machine tool = tool 1.
    void seed_two_tools() {
        state.temperature_state().init_extruders({"extruder", "extruder1"});
        state.update_from_status({{"extruder", {{"temperature", 55.0}, {"target", 55.0}}},
                                  {"extruder1", {{"temperature", 260.0}, {"target", 260.0}}}});
        helix::ui::UpdateQueue::instance().drain();
    }
};

TEST_CASE_METHOD(
    TempGraphOverlayPickFixture,
    "TempGraphOverlay: a custom-entry send reaches the target tool, not the active one",
    "[temp_graph_overlay][active-extruder][target_tool]") {
    // The static XML callbacks resolve the global overlay instance.
    TempGraphOverlay& overlay = get_global_temp_graph_overlay();
    helix::ToolState::instance().init_subjects(true);
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json{"extruder", "extruder1"});
    helix::ToolState::instance().init_tools(hw);
    helix::ToolState::instance().update_from_status({{"toolhead", {{"extruder", "extruder"}}}});
    seed_two_tools();
    helix::ui::TargetTool::instance().attach(state);
    helix::ui::TargetTool::instance().pick(1);
    helix::ui::UpdateQueue::instance().drain();

    TempGraphOverlayTestAccess::set_deps(overlay, &state, &service);
    TempGraphOverlayTestAccess::set_mode(overlay, TempGraphOverlay::Mode::Nozzle);

    // The precondition: the card shows tool 2 while the machine's active
    // tool is tool 1.
    REQUIRE(state.temperature_state().active_extruder_name() == "extruder");
    client.clear_gcode_script_history();

    // The click that opens the custom-entry keypad captures the target's
    // extruder before the keypad's stacked push deactivates this overlay.
    TempGraphOverlayTestAccess::custom_clicked(overlay);
    overlay.on_deactivate(DeactivateReason::NavigateAway);

    // The user confirms 200C. The gcode must name the TARGET extruder.
    TempGraphOverlayTestAccess::keypad_confirm(overlay, 200.0f);

    const auto& hist = client.gcode_script_history();
    auto mentions = [](const char* needle) {
        return [needle](const std::string& g) { return g.find(needle) != std::string::npos; };
    };
    REQUIRE(std::any_of(hist.begin(), hist.end(),
                        mentions("SET_HEATER_TEMPERATURE HEATER=extruder1 TARGET=200")));
    REQUIRE(std::none_of(hist.begin(), hist.end(), mentions("HEATER=extruder ")));
    REQUIRE(hist.size() == 1);

    TempGraphOverlayTestAccess::set_deps(overlay, nullptr, nullptr);
    helix::ui::TargetTool::instance().deinit_subjects();
}

TEST_CASE_METHOD(TempGraphOverlayPickFixture,
                 "TempGraphOverlay: a non-chamber heater_generic is a series with a target",
                 "[temp_graph_overlay][heater_generic]") {
    auto& tsm = helix::sensors::TemperatureSensorManager::instance();
    tsm.init_subjects();
    tsm.discover(helix::test::discovery_of(
        {"heater_generic filament_dryer", "temperature_sensor mcu_temp"}));

    auto& overlay = get_global_temp_graph_overlay();
    TempGraphOverlayTestAccess::set_deps(overlay, &state, nullptr);
    TempGraphOverlayTestAccess::discover(overlay);

    auto dryer =
        TempGraphOverlayTestAccess::series_has_target(overlay, "heater_generic filament_dryer");
    REQUIRE(dryer.has_value());
    REQUIRE(*dryer);

    TempGraphOverlayTestAccess::set_deps(overlay, nullptr, nullptr);
    tsm.discover({});
}

TEST_CASE_METHOD(TempGraphOverlayPickFixture,
                 "TempGraphOverlay: preset targets follow the slot's material, a branded one as "
                 "the Filament panel shows it",
                 "[temp_graph_overlay][preset_refresh][branded]") {
    auto& sm = helix::SettingsManager::instance();
    sm.init_subjects();
    const bool saved = sm.get_material_presets_heat_bed_and_chamber();
    sm.set_material_presets_heat_bed_and_chamber(true);
    auto& materials = helix::MaterialSettingsManager::instance();
    materials.init();
    materials.reset_preset_materials();
    // The overlay is built before every change below, as it is at startup.
    TempGraphOverlay& overlay = get_global_temp_graph_overlay();
    overlay.ensure_subjects();
    seed_two_tools();
    TempGraphOverlayTestAccess::set_deps(overlay, &state, &service);
    lv_obj_t* strip = lv_obj_create(lv_screen_active());
    const auto shown = [&](TempGraphOverlay::Mode mode) {
        TempGraphOverlayTestAccess::configure_strip(overlay, mode, strip);
        return TempGraphOverlayTestAccess::preset_target_c(overlay, 1);
    };

    // A slot reassigned to another material.
    materials.set_preset_material(0, "PC");
    const auto pc = filament::find_material("PC");
    REQUIRE(pc);
    CHECK(shown(TempGraphOverlay::Mode::Nozzle) == pc->nozzle_recommended());
    CHECK(shown(TempGraphOverlay::Mode::Bed) == pc->bed_temp);
    materials.reset_preset_materials();

    // The slot's material given new temperatures.
    filament::MaterialOverride hotter;
    hotter.nozzle_min = 201;
    hotter.nozzle_max = 201;
    hotter.bed_temp = 66;
    materials.set_override("PLA", hotter);
    CHECK(shown(TempGraphOverlay::Mode::Nozzle) == 201);
    CHECK(shown(TempGraphOverlay::Mode::Bed) == 66);
    materials.clear_override("PLA");

    helix::printer::EffectiveFilament product;
    product.id = "test:pla-product";
    product.brand = "Test Brand";
    product.name = "PLA Product";
    product.type = "PLA";
    product.nozzle_recommended = 237;
    product.bed_temp = 71;
    materials.set_preset_filament(0, product);
    const auto pla = filament::find_material("PLA");
    REQUIRE(pla);
    REQUIRE(pla->nozzle_recommended() != 237);
    REQUIRE(pla->bed_temp != 71);
    const auto panel = helix::presets::slot_temps(0);
    REQUIRE(panel);
    REQUIRE(panel->nozzle == 237);
    REQUIRE(panel->bed == 71);

    CHECK(shown(TempGraphOverlay::Mode::Bed) == panel->bed);
    CHECK(shown(TempGraphOverlay::Mode::Nozzle) == panel->nozzle);
    CHECK(TempGraphOverlayTestAccess::preset_temp_text(overlay, 0) ==
          helix::presets::nozzle_temp_label(0));

    client.clear_gcode_script_history();
    TempGraphOverlayTestAccess::set_mode(overlay, TempGraphOverlay::Mode::Nozzle);
    TempGraphOverlayTestAccess::click_named("preset_1", lv_screen_active());
    helix::ui::UpdateQueue::instance().drain();
    const auto& hist = client.gcode_script_history();
    const auto sent = [&hist](const std::string& g) {
        return std::find(hist.begin(), hist.end(), g) != hist.end();
    };
    CHECK(sent("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=237"));
    CHECK(sent("SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=71"));

    materials.clear_preset_filament(0);
    materials.reset_preset_materials();
    sm.set_material_presets_heat_bed_and_chamber(saved);
    lv_obj_delete(strip);
    TempGraphOverlayTestAccess::set_deps(overlay, nullptr, nullptr);
}

TEST_CASE_METHOD(TempGraphHeatFixture,
                 "Temp overlay preset watchers do not outlive the open overlay",
                 "[temp_graph_overlay][preset_mark][2183]") {
    auto& overlay = get_global_temp_graph_overlay();
    // Every watcher of the presets' names and marks: the markup's bindings and
    // the overlay's own, which refit a button when either changes.
    const auto watchers = [](int slot) {
        lv_subject_t* named = helix::presets::name_subject(slot);
        lv_subject_t* marked = helix::presets::has_macro_subject(slot);
        REQUIRE(named != nullptr);
        REQUIRE(marked != nullptr);
        return lv_ll_get_len(&named->subs_ll) + lv_ll_get_len(&marked->subs_ll);
    };
    const auto all_watchers = [&] {
        int sum = 0;
        for (int slot = 0; slot < helix::presets::kPresetCount; ++slot)
            sum += watchers(slot);
        return sum;
    };

    const int before = all_watchers();
    overlay.open(TempGraphOverlay::Mode::Nozzle, lv_screen_active());
    settle();
    // Two of its own per slot: the name and the mark.
    REQUIRE(all_watchers() > before + 2 * helix::presets::kPresetCount - 1);

    // Closed: the overlay's own are gone, whatever the markup still binds.
    NavigationManager::instance().go_back();
    settle();
    const int closed = all_watchers();
    INFO("watchers before " << before << ", closed " << closed);
    CHECK(closed <= before);
}

TEST_CASE_METHOD(TempGraphSwatchFixture,
                 "Temp graph series chips paint a swatch dot and light while their series shows",
                 "[temp_graph][swatch]") {
    auto& overlay = get_global_temp_graph_overlay();
    overlay.open(TempGraphOverlay::Mode::Nozzle, lv_screen_active());
    settle();
    lv_obj_t* root = overlay.get_root();
    REQUIRE(root != nullptr);
    lv_obj_t* chip_row = lv_obj_find_by_name(root, "chip_row");
    REQUIRE(chip_row != nullptr);
    const uint32_t chips = lv_obj_get_child_count(chip_row);
    REQUIRE(chips > 0);
    for (uint32_t i = 0; i < chips; ++i) {
        INFO("chip " << i);
        lv_obj_t* dot = lv_obj_get_child(lv_obj_get_child(chip_row, static_cast<int32_t>(i)), 0);
        REQUIRE(dot != nullptr);
        CHECK(helix::ui::has_swatch_paint(dot));
        CHECK(lv_obj_get_style_radius(dot, LV_PART_MAIN) == LV_RADIUS_CIRCLE);
        // The dot shows its series' color, as the chip's color subject holds it.
        lv_subject_t* color =
            lv_xml_get_subject(nullptr, ("temp_graph_chip_color_" + std::to_string(i)).c_str());
        REQUIRE(color != nullptr);
        CHECK(lv_color_eq(helix::ui::swatch_color_of(dot), lv_subject_get_color(color)));
    }

    // The chip's XML binds its checked state to this subject, which says
    // whether the series is drawn.
    lv_obj_t* chip = lv_obj_get_child(chip_row, 0);
    lv_subject_t* visible = lv_xml_get_subject(nullptr, "temp_graph_chip_visible_0");
    REQUIRE(visible != nullptr);
    const int32_t visible_before = lv_subject_get_int(visible);
    CHECK(lv_obj_has_state(chip, LV_STATE_CHECKED) == (visible_before == 1));
    lv_obj_send_event(chip, LV_EVENT_CLICKED, nullptr);
    settle();
    CHECK(lv_subject_get_int(visible) == 1 - visible_before);
    CHECK(lv_obj_has_state(chip, LV_STATE_CHECKED) == (visible_before == 0));
    lv_obj_send_event(chip, LV_EVENT_CLICKED, nullptr);
    settle();
    CHECK(lv_obj_has_state(chip, LV_STATE_CHECKED) == (visible_before == 1));
    // A hidden series' chip stays fully opaque, so its name reads on any theme.
    CHECK(lv_obj_get_style_opa(chip, LV_PART_MAIN) == LV_OPA_COVER);
    NavigationManager::instance().go_back();
    settle();
}

TEST_CASE_METHOD(TempGraphSwatchFixture,
                 "Temp graph series colors come from the theme and map back from either set",
                 "[temp_graph][swatch][palette]") {
    for (int i = 0; i < helix::kTempGraphPaletteSize; ++i) {
        CAPTURE(i);
        const std::string token = "temp_series_" + std::to_string(i);
        CHECK(
            lv_color_eq(helix::temp_graph_series_color(i), theme_manager_get_color(token.c_str())));
        // A color saved under either theme maps back to its slot.
        CHECK(helix::temp_graph_series_index(theme_manager_get_color((token + "_dark").c_str())) ==
              i);
        CHECK(helix::temp_graph_series_index(theme_manager_get_color((token + "_light").c_str())) ==
              i);
    }
    // The palette wraps, and a color it does not hold maps to no slot.
    CHECK(lv_color_eq(helix::temp_graph_series_color(helix::kTempGraphPaletteSize),
                      helix::temp_graph_series_color(0)));
    CHECK(helix::temp_graph_series_index(lv_color_hex(0x010203)) == -1);
}

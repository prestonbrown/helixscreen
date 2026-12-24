// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_panel_filament.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/filament_panel_test_access.h"
#include "../test_helpers/material_settings_scope.h"
#include "../test_helpers/overlay_nav_scope.h"
#include "../test_helpers/scoped_geometry.h"
#include "../test_helpers/scoped_int_subject.h"
#include "../test_helpers/scoped_moonraker_api.h"
#include "../test_helpers/scoped_pointer_indev.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "material_settings_manager.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "preset_materials.h"
#include "printer_discovery.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"
#include "tool_state.h"

#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// The mark on a material preset whose material runs a macro: it shows only
// then, it leaves every other name where it was, and it takes no press from
// the button it sits on.

namespace {

using MaterialSettingsScope = helix::test::MaterialSettingsScope;
using Scripts = std::vector<std::string>;
using MaterialSettingsManager = helix::MaterialSettingsManager;

/// ABS with a bed temperature, so an override exists, and with @p macro when named.
filament::MaterialOverride abs_override(std::optional<std::string> macro) {
    filament::MaterialOverride result;
    result.nozzle_min = 250;
    result.nozzle_max = 250;
    result.bed_temp = 105;
    result.preheat_macro = std::move(macro);
    return result;
}

/// The Filament panel the way the app has it: the global one, built from its
/// markup over the global printer state and a mock printer, with a pointer to
/// press its buttons with. The panel is destroyed again on the way out.
struct MarkHarness {
    LVGLUITestFixture& fx;
    helix::test::OverlayNavScope nav;
    bool settings_live = (helix::SettingsManager::instance().init_subjects(), true);
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI api{client, get_printer_state()};
    ScopedMoonrakerApi installed{&api};
    helix_test::ScopedPointerIndev pointer;
    FilamentPanel& panel = get_global_filament_panel();
    lv_obj_t* root = nullptr;

    explicit MarkHarness(LVGLUITestFixture& f) : fx(f), nav(f.test_screen()) {
        helix::ToolState::instance().init_subjects(true);
        helix::AmsState::instance().init_subjects(true);
        helix::AmsState::instance().clear_backends();
        state().set_klippy_state_sync(helix::KlippyState::READY);
        state().temperature_state().init_extruders({"extruder"});
        discover({"extruder", "heater_bed"});
        // The preset subjects exist before any markup binds to them, as in the app.
        helix::presets::init_subjects();
        panel.init_subjects();
        panel.set_api(&api);
        root = static_cast<lv_obj_t*>(lv_xml_create(fx.test_screen(), "filament_panel", nullptr));
        REQUIRE(root != nullptr);
        panel.setup(root, fx.test_screen());
        // A printer that is connected and ready leaves the panel's controls enabled.
        lv_subject_t* nav_enabled = lv_xml_get_subject(nullptr, "nav_buttons_enabled");
        REQUIRE(nav_enabled != nullptr);
        lv_subject_set_int(nav_enabled, 1);
        settle();
    }
    ~MarkHarness() {
        helix::ui::UpdateQueue::instance().drain();
        for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
            lv_obj_delete(orphan);
        }
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_delete(root);
        fx.process_lvgl(10);
    }
    MarkHarness(const MarkHarness&) = delete;
    MarkHarness& operator=(const MarkHarness&) = delete;

    static helix::PrinterState& state() {
        return get_printer_state();
    }

    /// What the printer says it has.
    static void discover(std::vector<std::string> objects) {
        helix::PrinterDiscovery hardware;
        hardware.parse_objects(nlohmann::json(objects));
        state().set_hardware(hardware);
        helix::ToolState::instance().init_tools(hardware);
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain();
        fx.process_lvgl(30);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// The first widget called @p name under @p from that is on screen.
    static lv_obj_t* shown_widget(lv_obj_t* from, std::string_view name) {
        if (lv_obj_is_hidden(from)) {
            return nullptr;
        }
        const char* own = lv_obj_get_name(from);
        if (own && name == own) {
            return from;
        }
        for (uint32_t i = 0; i < lv_obj_get_child_count(from); ++i) {
            if (lv_obj_t* found =
                    shown_widget(lv_obj_get_child(from, static_cast<int32_t>(i)), name)) {
                return found;
            }
        }
        return nullptr;
    }

    lv_obj_t* shown(const char* name) {
        lv_obj_t* found = shown_widget(root, name);
        REQUIRE(found != nullptr);
        return found;
    }

    lv_obj_t* under(lv_obj_t* parent, const char* name) {
        lv_obj_t* found = lv_obj_find_by_name(parent, name);
        REQUIRE(found != nullptr);
        return found;
    }

    /// Where @p preset's macro mark shows: before its name, before its
    /// temperature line, in both places or nowhere. The mark's widgets are
    /// <stem>_macro_mark and <stem>_macro_mark_temps.
    static std::string_view mark_place(lv_obj_t* preset, std::string_view stem) {
        const std::string by_name = std::string(stem) + "_macro_mark";
        const std::string by_temps = std::string(stem) + "_macro_mark_temps";
        lv_obj_t* name = lv_obj_find_by_name(preset, by_name.c_str());
        lv_obj_t* temps = lv_obj_find_by_name(preset, by_temps.c_str());
        REQUIRE(name != nullptr);
        REQUIRE(temps != nullptr);
        const bool before_name = !lv_obj_is_hidden(name);
        const bool before_temps = !lv_obj_is_hidden(temps);
        if (before_name && before_temps) {
            return "both";
        }
        return before_name ? "name" : before_temps ? "temps" : "none";
    }

    lv_area_t area(lv_obj_t* widget) {
        lv_obj_update_layout(root);
        lv_area_t bounds{};
        lv_obj_get_coords(widget, &bounds);
        return bounds;
    }

    static int center_x(const lv_area_t& bounds) {
        return (bounds.x1 + bounds.x2) / 2;
    }

    /// A finger held on @p preset's name until the hold fires, then lifted.
    /// The picker's dialog when one opened.
    lv_obj_t* hold(lv_obj_t* preset) {
        const lv_area_t name = area(under(preset, "preset_material_name"));
        const int x = center_x(name);
        const int y = (name.y1 + name.y2) / 2;
        pointer.press(x, y);
        pointer.hold(pointer.long_press_hold_ms());
        settle();
        lv_obj_t* dialog = lv_obj_find_by_name(fx.test_screen(), "filament_catalog_picker");
        pointer.release(x, y);
        settle();
        return dialog;
    }
};

constexpr const char* kUnmarked[] = {"preset_pla", "preset_petg", "preset_tpu"};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A preset carries the macro mark only while its material names a macro",
                 "[filament_preset_mark][2183]") {
    struct Row {
        bool spool;                       // the spool's own preset, else the fixed ABS one
        std::optional<std::string> macro; // nullopt: no override
    };
    const Row row = GENERATE(values<Row>({{false, std::nullopt},
                                          {false, ""},
                                          {false, "HEAT_ABS"},
                                          {true, std::nullopt},
                                          {true, "HEAT_ABS"}}));
    CAPTURE(row.spool, row.macro.value_or("(no override)"));
    MaterialSettingsScope settings;
    MarkHarness m(*this);
    if (row.spool) {
        // Slot 2 gives ABS up, so a loaded ABS is a material with no button of its own.
        MaterialSettingsManager::instance().set_preset_material(2, "ASA");
        helix::SlotInfo spool;
        spool.material = "ABS";
        helix::AmsStateTestAccess::seed_external_spool(spool);
    }
    if (row.macro) {
        MaterialSettingsManager::instance().set_override("ABS", abs_override(row.macro));
    }
    helix::presets::refresh_subjects();
    helix::ui::FilamentPanelTestAccess::update_spool_preset(m.panel);
    m.settle();

    const bool marked = row.macro && !row.macro->empty();
    if (row.spool) {
        CHECK(std::string(lv_subject_get_string(
                  lv_xml_get_subject(nullptr, "filament_spool_preset_name"))) == "ABS");
        CHECK(MarkHarness::mark_place(m.shown("preset_spool"), "spool_preset") ==
              (marked ? "name" : "none"));
        return;
    }
    REQUIRE(helix::presets::name(2) == "ABS");
    CHECK(MarkHarness::mark_place(m.shown("preset_abs"), "preset") == (marked ? "name" : "none"));
    for (const char* name : kUnmarked) {
        CHECK(MarkHarness::mark_place(m.shown(name), "preset") == "none");
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "A tap and a hold on a marked preset's name reach the button",
                 "[filament_preset_mark][2183]") {
    MaterialSettingsScope settings;
    MarkHarness m(*this);
    MarkHarness::discover({"extruder", "heater_bed", "gcode_macro HEAT_ABS"});
    MaterialSettingsManager::instance().set_override("ABS", abs_override("HEAT_ABS"));
    helix::presets::refresh_subjects();
    m.settle();
    m.client.clear_gcode_script_history();

    lv_obj_t* abs = m.shown("preset_abs");
    REQUIRE(MarkHarness::mark_place(abs, "preset") == "name");
    const lv_area_t name = m.area(m.under(abs, "preset_material_name"));
    const int x = MarkHarness::center_x(name);
    const int y = (name.y1 + name.y2) / 2;
    lv_point_t at{x, y};
    lv_obj_t* hit = lv_indev_search_obj(lv_screen_active(), &at);
    INFO("pointer at " << x << "," << y << " hits " << (hit ? lv_obj_get_name(hit) : "nothing")
                       << " (button " << lv_obj_get_name(abs) << "), button disabled "
                       << lv_obj_has_state(abs, LV_STATE_DISABLED) << ", hidden "
                       << lv_obj_is_hidden(abs));
    REQUIRE(hit == abs);

    m.pointer.press(x, y);
    m.pointer.release(x, y);
    m.settle();
    CHECK(m.client.gcode_script_history() == Scripts{"HEAT_ABS"});

    m.client.clear_gcode_script_history();
    lv_obj_t* dialog = m.hold(abs);
    REQUIRE(dialog != nullptr);
    // The hold opened the picker and ended its press: the lift ran no tap.
    CHECK(m.client.gcode_script_history().empty());

    // The picker's row names what the preset runs, and opens that material's setting.
    lv_obj_t* row = lv_obj_find_by_name(dialog, "preheat_macro_row");
    REQUIRE(row != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(row));
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(dialog, "preheat_macro_label_heats")));
    CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(dialog, "preheat_macro_value"))) ==
          "HEAT_ABS");
    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    m.settle();
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "material_editing")) == 1);
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "material_edit_name"))) ==
          "ABS");
}

TEST_CASE_METHOD(LVGLUITestFixture, "The hold's row names the macro and opens its material",
                 "[filament_preset_mark][2183]") {
    // A choice left over that the macro heats, with no macro named.
    filament::MaterialOverride cleared = abs_override(std::nullopt);
    cleared.macro_handles_heating = false;
    struct Row {
        const char* material; // whose override is set; nullptr: none
        filament::MaterialOverride override_;
        const char* macro; // what the row names; "" reads None
        const char* opens;
    };
    const Row row = GENERATE_COPY(values<Row>({{nullptr, {}, "", "ABS"},
                                               {"ASA", abs_override("HEAT_ASA"), "HEAT_ASA", "ASA"},
                                               {"ABS", cleared, "", "ABS"}}));
    CAPTURE(row.opens, row.macro);
    MaterialSettingsScope settings;
    MarkHarness m(*this);
    if (row.material) {
        MaterialSettingsManager::instance().set_override(row.material, row.override_);
    }
    helix::presets::refresh_subjects();
    m.settle();

    lv_obj_t* abs = m.shown("preset_abs");
    const bool named = row.macro[0] != '\0';
    if (named) {
        // The generic ABS preset carries ASA's mark while ABS names no macro.
        REQUIRE(std::string(lv_label_get_text(m.under(abs, "preset_material_name"))) == "ABS/ASA");
        CHECK(MarkHarness::mark_place(abs, "preset") == "name");
        for (const char* name : kUnmarked) {
            CHECK(MarkHarness::mark_place(m.shown(name), "preset") == "none");
        }
    }
    lv_obj_t* dialog = m.hold(abs);
    REQUIRE(dialog != nullptr);
    // The field opens with the switch on, so the row reads Macro.
    CHECK_FALSE(lv_obj_is_hidden(m.under(dialog, "preheat_macro_label_heats")));
    CHECK(lv_obj_is_hidden(m.under(dialog, "preheat_macro_label")));
    CHECK(lv_obj_is_hidden(m.under(dialog, "preheat_macro_none")) == named);
    lv_obj_t* value = m.under(dialog, "preheat_macro_value");
    CHECK(lv_obj_is_hidden(value) != named);
    CHECK(std::string(lv_label_get_text(value)) == row.macro);

    lv_obj_send_event(lv_obj_find_by_name(dialog, "preheat_macro_row"), LV_EVENT_CLICKED, nullptr);
    m.settle();
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "material_edit_name"))) ==
          row.opens);
    if (!named) {
        lv_subject_t* heats = lv_xml_get_subject(nullptr, "material_macro_heats");
        REQUIRE(heats != nullptr);
        CHECK(lv_subject_get_int(heats) == 1);
    }
}

// Crossing into the one-row layout rebuilds the presets in place, freeing the
// grid's buttons; the panel goes on with the new ones. Under ASan a panel that
// kept the freed buttons reads freed memory here.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "A screen size that rebuilds the presets leaves the panel on the new buttons",
                 "[filament][filament_preset_mark]") {
    const bool spool_chosen = GENERATE(false, true);
    CAPTURE(spool_chosen);
    MaterialSettingsScope settings;
    helix::test::ScopedGeometry wide(800, 480);
    MarkHarness m(*this);
    REQUIRE(lv_obj_find_by_name(m.root, "preset_grid") != nullptr);
    const char* chosen = spool_chosen ? "preset_spool" : "preset_abs";
    if (spool_chosen) {
        // Slot 2 gives ABS up, so a loaded ABS is a material with no button of its own.
        MaterialSettingsManager::instance().set_preset_material(2, "ASA");
        helix::SlotInfo spool;
        spool.material = "ABS";
        helix::AmsStateTestAccess::seed_external_spool(spool);
        helix::ui::FilamentPanelTestAccess::update_spool_preset(m.panel);
        helix::ui::FilamentPanelTestAccess::handle_spool_preset_button(m.panel);
    } else {
        m.panel.set_material(2);
    }
    m.settle();

    helix::test::ScopedGeometry micro(480, 272);
    m.settle();
    REQUIRE(lv_obj_find_by_name(m.root, "preset_grid") == nullptr);
    // The selection made before the rebuild shows on the new buttons.
    CHECK(lv_obj_has_state(m.shown(chosen), LV_STATE_CHECKED));

    // Every preset is measured again, and a new selection lands on the button shown.
    helix::presets::refresh_subjects();
    m.panel.set_material(0);
    m.settle();
    CHECK(lv_obj_has_state(m.shown("preset_pla"), LV_STATE_CHECKED));
    CHECK_FALSE(lv_obj_has_state(m.shown(chosen), LV_STATE_CHECKED));
}

// A panel set up on a fresh tree after its old one is gone, as a rebuild does:
// the preset data refreshed during setup measures the new buttons only. A
// preset changed in between makes that refresh notify every observer.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Setting the panel up on a new tree measures only the new presets",
                 "[filament][filament_preset_mark]") {
    MaterialSettingsScope settings;
    MarkHarness m(*this);
    lv_obj_t* fresh =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "filament_panel", nullptr));
    REQUIRE(fresh != nullptr);
    lv_obj_delete(m.root);
    m.root = fresh;
    MaterialSettingsManager::instance().set_preset_material(1, "ASA");
    m.panel.setup(fresh, test_screen());
    m.settle();

    m.panel.set_material(1);
    m.settle();
    CHECK(lv_obj_has_state(m.shown("preset_petg"), LV_STATE_CHECKED));
}

// A rotation builds the presets twice over: the panel's layout <if>, then the
// Material card's own <if>s, new in that same notification. The selection
// shows on the buttons left standing, and a preset changed afterwards is
// measured and selected on them.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "A preset changed after a rotation reaches the rotated layout's buttons",
                 "[filament][filament_preset_mark]") {
    MaterialSettingsScope settings;
    helix::test::ScopedIntSubject landscape("ui_is_portrait", 0);
    MarkHarness m(*this);
    m.panel.set_material(2);
    m.settle();

    helix::test::ScopedIntSubject portrait("ui_is_portrait", 1);
    m.settle();
    CHECK(lv_obj_has_state(m.shown("preset_abs"), LV_STATE_CHECKED));

    MaterialSettingsManager::instance().set_preset_material(2, "ASA");
    helix::presets::refresh_subjects();
    m.panel.set_material(1);
    m.settle();
    CHECK(lv_obj_has_state(m.shown("preset_petg"), LV_STATE_CHECKED));
    CHECK_FALSE(lv_obj_has_state(m.shown("preset_abs"), LV_STATE_CHECKED));
}

// Preset reassignment behind FilamentPanel's catalog picker: the check-then-save step
// FilamentPanel::reassign_preset() runs, and the save half of reset_presets_to_defaults().

using namespace helix;

TEST_CASE("a preset takes a known material in a real slot, and reset restores the four",
          "[material_settings][presets][validate]") {
    using helix::filament_presets::reassign_preset_if_valid;
    auto& mgr = MaterialSettingsManager::instance();
    mgr.reset_preset_materials();

    CHECK(helix::filament_presets::validate_reassignment(3, "PC"));
    REQUIRE(reassign_preset_if_valid(2, "PA"));
    CHECK(mgr.get_preset_materials()[2] == "PA");

    const auto before = mgr.get_preset_materials();
    const struct {
        int slot;
        const char* material;
    } refused[] = {{-1, "PLA"}, {4, "PLA"}, {0, ""}, {0, "NOT_A_REAL_MATERIAL"}};
    for (const auto& row : refused) {
        CAPTURE(row.slot, row.material);
        CHECK_FALSE(reassign_preset_if_valid(row.slot, row.material));
        CHECK(mgr.get_preset_materials() == before);
    }

    helix::filament_presets::reset_to_defaults();
    const auto p = mgr.get_preset_materials();
    CHECK(p[0] == "PLA");
    CHECK(p[1] == "PETG");
    CHECK(p[2] == "ABS");
    CHECK(p[3] == "TPU");
    mgr.reset_preset_materials();
}

// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_manager.h"

#include "../test_helpers/afc_wire.h"
#include "../test_helpers/toolhead_widget_fixtures.h"
#include "../ui_test_utils.h"
#include "panel_widget_config.h"
#include "scope_exit.h"
#include "src/ui/panel_widgets/toolhead_widget.h"
#include "toolhead_preset_overlay.h"
#include "toolhead_preset_slots.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using nlohmann::json;
using Kind = ToolheadPresetSlot::Kind;

namespace {

/// A 2x3 tile at the medium tier: two cells across, three down.
constexpr Box kTall{helix::test::kTileWideW, 3 * helix::test::kTileCellH + 12, SizeRung::Full};

struct PresetFixture : public PlateFixture {
    void build_tall(PanelWidgetHarness<ToolheadWidget>& h) {
        h.resize(2, 3, kTall.w, kTall.h);
        settle();
        REQUIRE(rung_subject() == static_cast<int>(SizeRung::Full));
        REQUIRE(subject_int("toolhead_show_presets") == 1);
        mock.clear_gcode_script_history();
    }
    void tap_slot(PanelWidgetHarness<ToolheadWidget>& h, int index) {
        const std::string name = "toolhead_preset_" + std::to_string(index);
        lv_obj_send_event(part(h, name.c_str()), LV_EVENT_CLICKED, nullptr);
        drain();
    }
    static json slots_config(std::initializer_list<json> entries) {
        json array = json::array();
        for (const auto& entry : entries)
            array.push_back(entry);
        return json{{"presets", array}};
    }
};

/// A tool changer with head 0 mounted.
std::unique_ptr<GateBackend> make_dock_backend() {
    return std::make_unique<GateBackend>(3);
}

ToolheadPresetSlot position(MotionPreset p) {
    ToolheadPresetSlot slot;
    slot.kind = Kind::Position;
    slot.position = p;
    return slot;
}

ToolheadPresetSlot of_kind(Kind kind, std::string macro = {}) {
    ToolheadPresetSlot slot;
    slot.kind = kind;
    slot.macro = std::move(macro);
    return slot;
}

void check_same(const ToolheadPresetSlot& a, const ToolheadPresetSlot& b) {
    CHECK(a.kind == b.kind);
    if (a.kind == Kind::Position && b.kind == Kind::Position)
        CHECK(a.position == b.position);
    CHECK(a.macro == b.macro);
}

} // namespace

// The toolhead widget's preset slots on a 2x3 tile: what each slot shows, what a
// tap sends, and the Dock tool slot on the machines that can dock a tool.

// Preset slots (a 2x3 tile)

TEST_CASE_METHOD(PresetFixture, "toolhead presets: a part too tall to clear is announced",
                 "[widget_size][toolhead][presets]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    // Z travel is 200mm; a 199.5mm part leaves under 1mm above it.
    bed->put(true, 199.5);
    drain();
    CHECK(subject_text("toolhead_lift_text") == part_too_tall_text());
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: Z down never ends below a part on the bed",
                 "[widget_size][toolhead][presets]") {
    PanelWidgetHarness<ToolheadWidget> h(
        test_screen(),
        HarnessConfig{slots_config(
            {json{{"kind", "z_down"}}, json{{"kind", "z_up"}}, json{{"kind", "empty"}}})},
        "toolhead", state());
    set_position(10000, 10000, 2000);
    bed->put(true, 38.0);
    drain();
    build_tall(h);
    CHECK(subject_text("toolhead_preset_0_label") == "Z -10");
    CHECK(subject_int("toolhead_preset_2_state") == 0);
    CHECK_FALSE(shown(part(h, "toolhead_preset_2")));

    tap_slot(h, 0);
    INFO(all_scripts());
    CHECK(all_scripts().find("Z43") != std::string::npos);
    CHECK(xy_moves() == 0);
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: Z down that would end below Z 0 is refused",
                 "[widget_size][toolhead][presets][z-floor]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(),
                                         HarnessConfig{slots_config({json{{"kind", "z_down"}}})},
                                         "toolhead", state());
    // position_min -5: Klipper would take the nozzle 5mm into the bed.
    state().update_from_status(
        {{"toolhead", {{"axis_minimum", {0, 0, -5, 0}}, {"axis_maximum", {250, 250, 200, 0}}}}});
    set_position(10000, 10000, 500);
    build_tall(h);
    std::vector<std::string> warnings;
    helix::ui::set_test_notification_warning_hook(
        [&warnings](const std::string& msg) { warnings.push_back(msg); });

    tap_slot(h, 0);
    INFO(all_scripts());
    CHECK(all_scripts().find(" Z") == std::string::npos);
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find("below 0") != std::string::npos);

    // From Z 15 the same step lands at Z 5.
    set_position(10000, 10000, 1500);
    tap_slot(h, 0);
    CHECK(all_scripts().find("Z5") != std::string::npos);

    // Something else raises the head to 30: the step starts from the report, not from 5.
    set_position(10000, 10000, 3000);
    tap_slot(h, 0);
    INFO(all_scripts());
    CHECK(all_scripts().find("Z20") != std::string::npos);
    CHECK(warnings.size() == 1);
    helix::ui::set_test_notification_warning_hook(nullptr);
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: a G-code offset change drops the counted Z",
                 "[widget_size][toolhead][presets][z-floor]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(),
                                         HarnessConfig{slots_config({json{{"kind", "z_down"}}})},
                                         "toolhead", state());
    set_position(10000, 10000, 1500);
    build_tall(h);
    std::vector<std::string> warnings;
    helix::ui::set_test_notification_warning_hook(
        [&warnings](const std::string& msg) { warnings.push_back(msg); });
    tap_slot(h, 0); // to Z 5, not yet reported
    // The offset moves every reported Z: the next step starts from the report, 15.
    lv_subject_set_int(motion().get_gcode_z_offset_subject(), 50);
    drain();
    tap_slot(h, 0);
    helix::ui::set_test_notification_warning_hook(nullptr);
    INFO(all_scripts());
    CHECK(warnings.empty());
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: Z up adds the step to the current height",
                 "[widget_size][toolhead][presets]") {
    PanelWidgetHarness<ToolheadWidget> h(
        test_screen(), HarnessConfig{slots_config({json{{"kind", "z_up"}}})}, "toolhead", state());
    set_position(10000, 10000, 2000);
    build_tall(h);
    tap_slot(h, 0);
    INFO(all_scripts());
    // Relative: an absolute target from a stale-low Z would descend.
    CHECK(all_scripts().find("G91") != std::string::npos);
    CHECK(all_scripts().find("Z10") != std::string::npos);
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: unhomed, the moving slots are inert",
                 "[widget_size][toolhead][presets]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    set_homed("");
    settle();
    mock.clear_gcode_script_history();
    for (int i = 0; i < 3; ++i) {
        const std::string name = "toolhead_preset_" + std::to_string(i);
        INFO(name);
        CHECK(lv_obj_has_state(part(h, name.c_str()), LV_STATE_DISABLED));
        tap_slot(h, i);
    }
    CHECK(all_scripts().empty());
    CHECK_FALSE(get_global_motion_panel().is_visible());
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: the gear's panel saves each pick for the tile",
                 "[widget_size][toolhead][presets]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    REQUIRE(h.widget().has_edit_configure());
    h.widget().set_panel_id("home");
    OverlayBase* panel = h.widget().edit_settings_overlay();
    REQUIRE(panel != nullptr);
    auto& overlay = get_toolhead_preset_overlay();
    REQUIRE(panel == &overlay);

    PanelWidgetConfig& layout = cached_panel_widget_config("home");
    if (layout.page_count() == 0)
        layout.add_page();
    const auto kept_layout = layout.page_entries(0);
    PanelWidgetEntry entry;
    entry.id = "toolhead";
    entry.enabled = true;
    layout.page_entries_mut(0) = {entry};
    NavigationManager::instance().init();
    ScopeExit close([&] {
        overlay.destroy_overlay_ui();
        NavigationManager::instance().deinit_subjects();
        layout.page_entries_mut(0) = kept_layout;
    });
    // A key the panel does not own survives every save.
    PanelWidgetManager::instance().save_widget_config("home", "toolhead", {{"kept", 1}});
    REQUIRE(overlay.show(test_screen()));
    const auto saved = [&] { return layout.get_widget_config("toolhead"); };

    overlay.select_slot(2);
    // The choices run nine positions, Park, Z up, Z down, Macro, Empty.
    const auto choices = ToolheadPresetOverlay::choices(false);
    REQUIRE(choices.size() == 14);
    REQUIRE(choices[10].kind == ToolheadPresetSlot::Kind::ZUp);
    overlay.pick_choice(10);
    CHECK(toolhead_preset_slots_from_config(saved())[2].kind == ToolheadPresetSlot::Kind::ZUp);
    CHECK(saved().value("kept", 0) == 1);
    // The tile takes the saved config as the home screen comes back.
    h.widget().set_config(saved());
    drain();
    CHECK(subject_text("toolhead_preset_2_label") == "Z +10");

    // Macro opens the macro list; a macro picked there fills the slot.
    overlay.select_slot(0);
    overlay.pick_choice(12);
    CHECK(overlay.showing_macros());
    CHECK(toolhead_preset_slots_from_config(saved())[0].kind == ToolheadPresetSlot::Kind::Position);
    overlay.pick_macro("CLEAN_NOZZLE");
    CHECK_FALSE(overlay.showing_macros());
    const auto slots = toolhead_preset_slots_from_config(saved());
    CHECK(slots[0].kind == ToolheadPresetSlot::Kind::Macro);
    CHECK(slots[0].macro == "CLEAN_NOZZLE");
    CHECK(slots[2].kind == ToolheadPresetSlot::Kind::ZUp);
    h.widget().set_config(saved());
    drain();
    CHECK(subject_int("toolhead_preset_0_state") == 2);

    // A row of the list is a tap on its choice.
    overlay.select_slot(1);
    lv_obj_t* list = lv_obj_find_by_name(overlay.get_root(), "toolhead_preset_cfg_list");
    REQUIRE(list != nullptr);
    lv_obj_send_event(lv_obj_get_child(list, 9), LV_EVENT_CLICKED, nullptr);
    CHECK(toolhead_preset_slots_from_config(saved())[1].kind == ToolheadPresetSlot::Kind::Park);
}

// ---- Dock tool (#2179) ----

TEST_CASE_METHOD(PresetFixture,
                 "toolhead presets: the default third slot becomes Dock tool when the backend "
                 "arrives after the widget",
                 "[widget_size][toolhead][presets][dock]") {
    ToolChangerRig rig(3);
    rig.backend = nullptr;
    AmsState::instance().clear_backends();
    REQUIRE(AmsState::instance().get_backend() == nullptr);

    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    CHECK(subject_text("toolhead_preset_2_label") == "Park");
    CHECK(h.widget().preset_slots()[2].kind == ToolheadPresetSlot::Kind::Park);

    auto owned = make_dock_backend();
    GateBackend* backend = owned.get();
    AmsState::instance().set_backend(std::move(owned));
    drain();
    REQUIRE(AmsState::instance().get_backend() == backend);
    CHECK(subject_text("toolhead_preset_2_label") == "Dock tool");
    CHECK(subject_int("toolhead_preset_2_state") == 2);
    CHECK(h.widget().preset_slots()[2].kind == ToolheadPresetSlot::Kind::DockTool);

    // The backend leaving puts the default back.
    AmsState::instance().clear_backends();
    drain();
    CHECK(subject_text("toolhead_preset_2_label") == "Park");

    // A backend that learns it can dock only from a later status frame moves just the AMS
    // data revision.
    auto late = make_dock_backend();
    GateBackend* learner = late.get();
    learner->can_park = false;
    AmsState::instance().set_backend(std::move(late));
    drain();
    REQUIRE(subject_text("toolhead_preset_2_label") == "Park");
    learner->can_park = true;
    AmsState::instance().bump_data_revision();
    drain();
    CHECK(subject_text("toolhead_preset_2_label") == "Dock tool");
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: tapping Dock tool parks the mounted tool",
                 "[widget_size][toolhead][presets][dock]") {
    ToolChangerRig rig(3);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    REQUIRE(h.widget().preset_slots()[2].kind == ToolheadPresetSlot::Kind::DockTool);
    REQUIRE(ToolState::instance().active_tool_index() == 0);

    tap_slot(h, 2);
    CHECK(rig.backend->park_calls == 1);
    // Never raw gcode: the backend owns the command.
    CHECK(all_scripts().empty());
    CHECK(rig.warnings.empty());
    CHECK(rig.errors.empty());
}

TEST_CASE_METHOD(PresetFixture,
                 "toolhead presets: a saved Dock tool on a machine that cannot dock is inert",
                 "[widget_size][toolhead][presets][dock]") {
    ToolChangerRig rig(3);
    rig.backend->can_park = false;
    PanelWidgetHarness<ToolheadWidget> h(
        test_screen(),
        HarnessConfig{slots_config({json{{"kind", "position"}, {"position", "front"}},
                                    json{{"kind", "position"}, {"position", "center"}},
                                    json{{"kind", "tool_park"}}})},
        "toolhead", state());
    build_tall(h);
    REQUIRE(h.widget().preset_slots()[2].kind == ToolheadPresetSlot::Kind::DockTool);
    CHECK(subject_int("toolhead_preset_2_state") == 0);
    CHECK_FALSE(shown(part(h, "toolhead_preset_2")));

    tap_slot(h, 2);
    CHECK(rig.backend->park_calls == 0);
    CHECK(all_scripts().empty());
}

// The Toolhead widget's preset slots in its config: the defaults, the round trip,
// and what a malformed entry becomes.

TEST_CASE("toolhead presets: a JSON round trip keeps every kind and position",
          "[toolhead][presets]") {
    const std::vector<ToolheadPresetSlots> cases = {
        {position(MotionPreset::RearRight), of_kind(Kind::ZUp), of_kind(Kind::ZDown)},
        {of_kind(Kind::Macro, "CLEAN_NOZZLE"), of_kind(Kind::Empty), of_kind(Kind::Park)},
        {position(MotionPreset::FrontLeft), position(MotionPreset::Left),
         of_kind(Kind::Macro, "PURGE")},
        {of_kind(Kind::DockTool), position(MotionPreset::Center), of_kind(Kind::DockTool)},
        {position(MotionPreset::RearLeft), position(MotionPreset::Rear),
         position(MotionPreset::Right)},
        {position(MotionPreset::Front), position(MotionPreset::FrontRight), of_kind(Kind::Empty)},
    };
    for (const auto& slots : cases) {
        json config = {{"keep", true}};
        toolhead_preset_slots_to_config(slots, config);
        INFO(config.dump());
        CHECK(config["keep"] == true);
        const auto back = toolhead_preset_slots_from_config(config);
        for (std::size_t i = 0; i < slots.size(); ++i)
            check_same(back[i], slots[i]);
    }
}

TEST_CASE("toolhead presets: the picker offers Dock tool only where a tool can dock",
          "[toolhead][presets][dock]") {
    const auto count = [](const std::vector<ToolheadPresetSlot>& all, Kind kind) {
        return std::count_if(all.begin(), all.end(),
                             [kind](const ToolheadPresetSlot& s) { return s.kind == kind; });
    };
    const auto with = ToolheadPresetOverlay::choices(true);
    const auto without = ToolheadPresetOverlay::choices(false);
    CHECK(count(with, Kind::DockTool) == 1);
    CHECK(count(without, Kind::DockTool) == 0);
    // Plain Park stays on offer either way.
    CHECK(count(with, Kind::Park) == 1);
    CHECK(count(without, Kind::Park) == 1);
    CHECK(with.size() == without.size() + 1);
}

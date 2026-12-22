// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_motion_move_tab.cpp
 * @brief The Move tab's presets, Park fallback and gating
 *
 * Run with: ./build/bin/helix-tests "[motion][move-tab]"
 *
 * The motion panel's Jog/Move tab switch drives everything through the
 * motion_tab subject: the tab containers' hidden flags follow it, the preset
 * grid computes its target at tap time from the live axis envelope, and Park
 * resolves through StandardMacros, lifting Z and parking over the rear of the
 * plate when no park macro exists. Every grid button is disabled while a print
 * is active, the toolhead is busy, or the nav buttons are off, and the C++
 * handlers re-check the print and nav gates.
 */

#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_panel_motion.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/bed_occupancy_state_test_access.h"
#include "../test_helpers/holding_motion_api.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/part_on_bed.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "bed_occupancy_state.h"
#include "bed_plate_context.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_calibration_state.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "standard_macros.h"
#include "theme_manager.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

// The full status frame that makes the panel actionable: axes homed, a
// A centre-origin Voron 2.4 envelope (±175 in X/Y, 275 tall), klippy
// ready, no print running.
nlohmann::json ready_status(const char* homed_axes) {
    return {
        {"toolhead",
         {{"homed_axes", homed_axes},
          {"axis_minimum", {-175.0, -175.0, 0.0, 0.0}},
          {"axis_maximum", {175.0, 175.0, 275.0, 0.0}}}},
        {"gcode_move", {{"gcode_position", {10.0, 10.0, 10.0, 0.0}}}},
    };
}

using helix::HoldingAPI;

class MoveTabFixture : public LVGLUITestFixture {
  public:
    MoveTabFixture() {
        std::array<lv_obj_t*, kUiPanelCount> panels{};
        for (auto& p : panels)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels.data());

        helix::SettingsManager::instance().init_subjects();

        lv_obj_t* cached = nullptr;
        REQUIRE(get_global_motion_panel().show(lv_screen_active()));
        cached = get_global_motion_panel().get_root();
        drain();

        set_moonraker_api(&api_);
        api_.update_safety_limits_from_printer([&] { limits_done_ = true; },
                                               [&](const MoonrakerError&) { limits_done_ = true; });
        for (int i = 0; i < 200 && !limits_done_.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        client_.clear_gcode_script_history();

        get_printer_state().update_from_status(ready_status("xyz"));
        get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
        lv_subject_set_int(get_printer_state().print_state().get_print_state_enum_subject(),
                           static_cast<int>(helix::PrintJobState::STANDBY));
        // No live connection exists in the fixture, so the derived gate would
        // stay shut; set it the way a connected READY printer would.
        lv_subject_set_int(get_printer_state().network_state().get_nav_buttons_enabled_subject(),
                           1);
        drain();
    }

    ~MoveTabFixture() override {
        set_moonraker_api(previous_api_);
        if (lv_obj_t* top = Modal::get_top()) {
            Modal::hide(top);
        }
        StandardMacros::instance().reset();
        drain();
        StaticPanelRegistry::instance().destroy_all();
        drain();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    static void click(lv_obj_t* widget) {
        lv_obj_send_event(widget, LV_EVENT_CLICKED, nullptr);
        drain();
    }

    lv_obj_t* panel_widget(const char* name) const {
        lv_obj_t* widget = lv_obj_find_by_name(get_global_motion_panel().get_root(), name);
        REQUIRE(widget != nullptr);
        return widget;
    }

    std::string all_scripts() const {
        std::string joined;
        for (const auto& script : client_.gcode_script_history()) {
            joined += script;
            joined += "\n";
        }
        return joined;
    }

    // 350x350 with a 10% inset: the rear-right preset lands at 140.0/140.0
    // and the front row at Y -140.0.
    static constexpr float kRearRightXY = 140.0f;
    static constexpr float kFrontY = -140.0f;

    MoonrakerClientMock client_{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI api_{client_, get_printer_state()};
    IMoonrakerAPI* previous_api_ = get_moonraker_api();
    /// Discovery widens the motion safety window from the machine's own
    /// steppers; the centre-origin persona needs that before any bed gesture
    /// can target a negative coordinate.
    std::atomic<bool> limits_done_{false};
};

} // namespace

namespace {

/// Puts a part of @p height_mm on the bed for the panel to see, for the scope's life.
class ScopedPartOnBed {
  public:
    explicit ScopedPartOnBed(double height_mm) {
        bed_ = std::make_unique<helix::test::PartOnBed>(get_printer_state());
        MoveTabFixture::drain();
        bed_->put(true, height_mm);
        previous_ = helix::get_bed_occupancy_state();
        helix::set_bed_occupancy_state(&bed_->state());
    }
    ~ScopedPartOnBed() {
        helix::set_bed_occupancy_state(previous_);
    }
    ScopedPartOnBed(const ScopedPartOnBed&) = delete;
    ScopedPartOnBed& operator=(const ScopedPartOnBed&) = delete;

  private:
    std::unique_ptr<helix::test::PartOnBed> bed_;
    helix::BedOccupancyState* previous_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(MoveTabFixture, "motion tab switching toggles the tab containers",
                 "[motion][move-tab][xml]") {
    auto& ps = get_printer_state();
    // Jog is the panel's landing tab: the jog row is up, the Move tab is not.
    CHECK_FALSE(lv_obj_is_hidden(panel_widget("jog_row")));
    CHECK_FALSE(lv_obj_is_hidden(panel_widget("jog_modes_row")));
    CHECK(lv_obj_is_hidden(panel_widget("move_tab")));

    get_global_motion_panel().set_motion_tab(1);
    drain();
    CHECK(lv_obj_is_hidden(panel_widget("jog_row")));
    CHECK(lv_obj_is_hidden(panel_widget("jog_modes_row")));
    CHECK_FALSE(lv_obj_is_hidden(panel_widget("move_tab")));
    // The Z column stays on every tab.
    CHECK_FALSE(lv_obj_is_hidden(panel_widget("z_controls")));

    get_global_motion_panel().set_motion_tab(0);
    drain();
    CHECK_FALSE(lv_obj_is_hidden(panel_widget("jog_row")));
    CHECK(lv_obj_is_hidden(panel_widget("move_tab")));
}

TEST_CASE_METHOD(MoveTabFixture, "homed preset tap sends one absolute move", "[motion][move-tab]") {
    get_global_motion_panel().set_motion_tab(1);
    drain();

    click(panel_widget("preset_rear_right"));

    const std::string scripts = all_scripts();
    CHECK(scripts.find("G0 X140 Y140") != std::string::npos);
    // Exactly one absolute move, and no homing detour for homed axes.
    CHECK(scripts.find("G28") == std::string::npos);
    size_t move_entries = 0;
    for (const auto& script : client_.gcode_script_history()) {
        if (script.find("X140") != std::string::npos) {
            ++move_entries;
        }
    }
    CHECK(move_entries == 1);
}

TEST_CASE_METHOD(MoveTabFixture, "unhomed presets are disabled and send nothing",
                 "[motion][move-tab][xml]") {
    get_global_motion_panel().set_motion_tab(1);
    drain();
    lv_obj_t* preset = panel_widget("preset_front");
    CHECK_FALSE(lv_obj_has_state(preset, LV_STATE_DISABLED));

    // Any one axis unhomed is enough: X and Y homed, Z not.
    get_printer_state().update_from_status(ready_status("xy"));
    drain();
    for (const char* name :
         {"preset_rear_left", "preset_rear", "preset_rear_right", "preset_left", "preset_center",
          "preset_right", "preset_front_left", "preset_front", "preset_front_right"}) {
        INFO(name);
        CHECK(lv_obj_has_state(panel_widget(name), LV_STATE_DISABLED));
    }

    // The backstop: a click delivered anyway neither homes nor moves.
    lv_obj_remove_state(preset, LV_STATE_DISABLED);
    click(preset);
    INFO(all_scripts());
    CHECK(client_.gcode_script_history().empty());
}

TEST_CASE_METHOD(MoveTabFixture, "a preset lifts to clearance over the bed and what is on it",
                 "[motion][move-tab]") {
    // part height on the bed (0 = none), commanded Z, lift sent (nullptr = refused)
    const auto [part_mm, z, lift] = GENERATE(table<double, double, const char*>({
        {38.0, 10.0, "Z43"}, // the default 5mm clearance over the part
        {0.0, 0.2, "Z5"},
        {274.5, 10.0, nullptr}, // Z travel is 275mm, leaving under 1mm above it
    }));
    CAPTURE(part_mm, z);
    std::optional<ScopedPartOnBed> part;
    if (part_mm > 0) {
        part.emplace(part_mm);
    }
    get_printer_state().update_from_status(
        {{"gcode_move", {{"gcode_position", {10.0, 10.0, z, 0.0}}}}});
    get_global_motion_panel().set_motion_tab(1);
    drain();

    click(panel_widget("preset_front"));

    const std::string scripts = all_scripts();
    INFO(scripts);
    if (!lift) {
        CHECK(client_.gcode_script_history().empty());
        return;
    }
    const auto lifted = scripts.find(lift);
    const auto travel = scripts.find("Y-140");
    REQUIRE(lifted != std::string::npos);
    REQUIRE(travel != std::string::npos);
    CHECK(lifted < travel);
}

TEST_CASE_METHOD(MoveTabFixture, "park runs the macro, or lifts and parks over the rear",
                 "[motion][move-tab][xml]") {
    auto use_hardware = [](bool with_macro) {
        StandardMacros::instance().reset();
        helix::PrinterDiscovery hardware;
        hardware.parse_objects(with_macro ? nlohmann::json{"extruder", "gcode_macro PARK"}
                                          : nlohmann::json{"extruder"});
        StandardMacros::instance().init(hardware);
        REQUIRE(StandardMacros::instance().get(StandardMacroSlot::ParkToolhead).is_empty() !=
                with_macro);
    };
    auto park_from_move_tab = [this]() {
        get_global_motion_panel().set_motion_tab(1);
        drain();
        click(panel_widget("move_park"));
        return all_scripts();
    };

    SECTION("the configured macro") {
        use_hardware(true);
        const std::string scripts = park_from_move_tab();
        CHECK(scripts.find("PARK") != std::string::npos);
        CHECK(scripts.find("Y-140") == std::string::npos); // fallback not taken
    }
    SECTION("no macro") {
        use_hardware(false);
        // 350x350 plate, commanded Z 10: centered in X, 10mm inside the rear
        // edge, nozzle up 10mm, and never the front preset.
        const std::string scripts = park_from_move_tab();
        CHECK(scripts.find("PARK") == std::string::npos);
        CHECK(scripts.find("X0 ") != std::string::npos);
        CHECK(scripts.find("Y165") != std::string::npos);
        CHECK(scripts.find("Z20") != std::string::npos);
        CHECK(scripts.find("Y-140") == std::string::npos);
    }
    SECTION("no macro, the plate floor over a part is higher") {
        use_hardware(false);
        ScopedPartOnBed part(38.0);
        // Commanded Z 10: current + 10 is 20, the floor over a 38mm part is 43.
        const std::string scripts = park_from_move_tab();
        INFO(scripts);
        CHECK(scripts.find("Z43") != std::string::npos);
        CHECK(scripts.find("Y165") != std::string::npos);
        CHECK(scripts.find("Z20") == std::string::npos);
    }
    SECTION("no macro, a part too tall to clear") {
        use_hardware(false);
        ScopedPartOnBed part(274.5);
        park_from_move_tab();
        CHECK(client_.gcode_script_history().empty());
    }
    SECTION("unhomed: disabled, and sends nothing, macro or not") {
        use_hardware(GENERATE(false, true));
        get_global_motion_panel().set_motion_tab(1);
        drain();
        get_printer_state().update_from_status(ready_status(""));
        drain();
        lv_obj_t* park = panel_widget("move_park");
        CHECK(lv_obj_has_state(park, LV_STATE_DISABLED));

        lv_obj_remove_state(park, LV_STATE_DISABLED);
        click(park);
        INFO(all_scripts());
        CHECK(client_.gcode_script_history().empty());
    }
}

TEST_CASE_METHOD(MoveTabFixture, "an unhomed coordinate is disabled and its entry sends nothing",
                 "[motion][move-tab][coords][xml]") {
    lv_obj_t* root = get_global_motion_panel().get_root();
    // Header or portrait row, whichever this layout built
    auto group = [root](char axis) {
        const std::string suffix = std::string("_pos_") + axis + "_group";
        lv_obj_t* obj = lv_obj_find_by_name(root, ("header" + suffix).c_str());
        if (!obj) {
            obj = lv_obj_find_by_name(root, ("row" + suffix).c_str());
        }
        REQUIRE(obj != nullptr);
        return obj;
    };
    const struct {
        const char* homed;
        char unhomed;
    } rows[] = {{"yz", 'x'}, {"xz", 'y'}, {"xy", 'z'}};
    for (const auto& r : rows) {
        CAPTURE(r.homed);
        get_printer_state().update_from_status(ready_status(r.homed));
        drain();
        for (char axis : {'x', 'y', 'z'}) {
            CAPTURE(axis);
            CHECK(lv_obj_has_state(group(axis), LV_STATE_DISABLED) == (axis == r.unhomed));
        }
        client_.clear_gcode_script_history();
        get_global_motion_panel().request_axis_target(r.unhomed, 50.0);
        drain();
        INFO(all_scripts());
        CHECK(client_.gcode_script_history().empty());
    }

    // A homed axis still moves
    get_global_motion_panel().request_axis_target('y', 50.0);
    drain();
    CHECK(all_scripts().find("Y50") != std::string::npos);
}

TEST_CASE_METHOD(MoveTabFixture, "the grid greys out while the toolhead is busy, Z stays live",
                 "[motion][move-tab]") {
    auto& ps = get_printer_state();
    get_global_motion_panel().set_motion_tab(1);
    drain();

    lv_obj_t* preset = panel_widget("preset_center");
    lv_obj_t* park = panel_widget("move_park");
    lv_obj_t* z_up = panel_widget("z_up_small");

    ps.update_from_status({{"idle_timeout", {{"state", "Printing"}}}});
    drain();
    CHECK(lv_obj_has_state(preset, LV_STATE_DISABLED));
    CHECK(lv_obj_has_state(park, LV_STATE_DISABLED));
    CHECK_FALSE(lv_obj_has_state(z_up, LV_STATE_DISABLED));

    ps.update_from_status({{"idle_timeout", {{"state", "Ready"}}}});
    drain();
    CHECK_FALSE(lv_obj_has_state(preset, LV_STATE_DISABLED));
    CHECK_FALSE(lv_obj_has_state(park, LV_STATE_DISABLED));
}

TEST_CASE_METHOD(MoveTabFixture, "motors off opens the shared confirm", "[motion][move-tab]") {
    get_global_motion_panel().set_motion_tab(1);
    drain();

    click(panel_widget("move_motors_off"));

    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);

    // Dismissing the confirm must not disable the motors.
    lv_obj_t* secondary = lv_obj_find_by_name(dialog, "btn_secondary");
    REQUIRE(secondary != nullptr);
    click(secondary);
    CHECK(all_scripts().find("M84") == std::string::npos);
}

TEST_CASE_METHOD(MoveTabFixture, "a print or disabled nav gates the move grid",
                 "[motion][move-tab]") {
    auto& ps = get_printer_state();
    get_global_motion_panel().set_motion_tab(1);
    drain();

    lv_obj_t* preset = panel_widget("preset_rear_right");
    lv_obj_t* park = panel_widget("move_park");
    CHECK_FALSE(lv_obj_has_state(preset, LV_STATE_DISABLED));

    // The print gate rides the lifecycle pipeline (job_holds_machine ->
    // machine_motion_blocked), never the raw print_active subject: that reads 0
    // while a host-side pre-print block is already homing the toolhead.
    ps.update_from_status({{"print_stats", {{"state", "printing"}}}});
    drain();
    CHECK(lv_subject_get_int(ps.print_state().get_machine_motion_blocked_subject()) == 1);
    CHECK(lv_obj_has_state(preset, LV_STATE_DISABLED));
    CHECK(lv_obj_has_state(park, LV_STATE_DISABLED));

    ps.update_from_status({{"print_stats", {{"state", "standby"}}}});
    lv_subject_set_int(ps.network_state().get_nav_buttons_enabled_subject(), 0);
    drain();
    CHECK(lv_obj_has_state(preset, LV_STATE_DISABLED));

    lv_subject_set_int(ps.network_state().get_nav_buttons_enabled_subject(), 1);
    drain();
    CHECK_FALSE(lv_obj_has_state(preset, LV_STATE_DISABLED));

    // The backstop: with the gate shut, a synthesized click on an enabled
    // widget still moves nothing.
    ps.update_from_status({{"print_stats", {{"state", "printing"}}}});
    drain();
    lv_obj_remove_state(preset, LV_STATE_DISABLED);
    click(preset);
    CHECK(all_scripts().empty());
}

TEST_CASE_METHOD(MoveTabFixture,
                 "MotionPanel: a boot-time init_subjects() marks the panel initialized",
                 "[motion][move-tab][init]") {
    // SubjectInitializer initializes the panel before anything opens it; show()
    // skips init_subjects() only when the panel reports itself initialized.
    helix::ui::destroy_static_panels(); // the fixture's own panel is already initialized
    auto& panel = get_global_motion_panel();
    REQUIRE_FALSE(panel.are_subjects_initialized());

    panel.init_subjects();

    CHECK(panel.are_subjects_initialized());
}

namespace {

/// A point far outside the Bed tab's surface on the given side: every touch
/// there clamps to the plate's edge, so the target does not depend on the
/// test screen's size.
lv_point_t far_point(lv_obj_t* area, bool right, bool bottom) {
    lv_area_t c;
    lv_obj_get_coords(area, &c);
    return {right ? c.x2 + 1000 : c.x1 - 1000, bottom ? c.y2 + 1000 : c.y1 - 1000};
}

void bed_tap(lv_obj_t* area, lv_point_t at) {
    auto& panel = get_global_motion_panel();
    panel.handle_bed_touch(helix::BedTouch::Pressed, area, at);
    panel.handle_bed_touch(helix::BedTouch::Released, area, at);
    MoveTabFixture::drain();
}

/// Script entries that travel in XY.
size_t xy_moves(const MoonrakerClientMock& client) {
    size_t n = 0;
    for (const auto& script : client.gcode_script_history()) {
        if (script.find("G0 X") != std::string::npos) {
            ++n;
        }
    }
    return n;
}

std::string bed_readout() {
    return lv_subject_get_string(lv_xml_get_subject(nullptr, "motion_bed_readout"));
}

/// At rest the readout shows no drag target (the header carries the position).
bool readout_at_rest() {
    return bed_readout().find("X ") == std::string::npos;
}

} // namespace

TEST_CASE_METHOD(MoveTabFixture, "bed tab: each tap commits one move clamped to the plate",
                 "[motion][bed-tab]") {
    get_global_motion_panel().set_motion_tab(2);
    drain();
    lv_obj_t* area = panel_widget("bed_map_area");

    bed_tap(area, far_point(area, false, false));

    const std::string scripts = all_scripts();
    INFO(scripts);
    // Rear-left corner, inset by the clamp's edge margin; Z 10 needs no lift.
    CHECK(scripts.find("G0 X-174.979996 Y174.979996") != std::string::npos);
    CHECK(scripts.find('Z') == std::string::npos);
    CHECK(xy_moves(client_) == 1);

    // The same spot again is its own gesture
    bed_tap(area, far_point(area, false, false));
    CHECK(xy_moves(client_) == 2);
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: a tap lands on the point drawn under it",
                 "[motion][bed-tab]") {
    get_global_motion_panel().set_motion_tab(2);
    drain();
    lv_area_t plate;
    lv_obj_get_coords(panel_widget("bed_map_plate"), &plate);

    bed_tap(panel_widget("bed_map_area"), {(plate.x1 + plate.x2) / 2, (plate.y1 + plate.y2) / 2});

    double x = 0.0;
    double y = 0.0;
    for (const auto& script : client_.gcode_script_history()) {
        if (const auto at = script.find("G0 X"); at != std::string::npos) {
            REQUIRE(std::sscanf(script.c_str() + at, "G0 X%lf Y%lf", &x, &y) == 2);
        }
    }
    // The middle of the drawn plate is the middle of the bed, give or
    // take a pixel of rounding.
    CHECK(x == Catch::Approx(0.0).margin(1.5));
    CHECK(y == Catch::Approx(0.0).margin(1.5));
}

TEST_CASE_METHOD(MoveTabFixture,
                 "bed tab: the head follows a drag, and release sends only a new point",
                 "[motion][bed-tab]") {
    auto& panel = get_global_motion_panel();
    panel.set_motion_tab(2);
    drain();
    lv_obj_t* area = panel_widget("bed_map_area");

    panel.handle_bed_touch(helix::BedTouch::Pressed, area, far_point(area, false, false));
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, false));
    drain();
    // Rear-right is under the finger, on screen and already on its way.
    CHECK(bed_readout().find("X 175.0  Y 175.0") != std::string::npos);
    CHECK(xy_moves(client_) == 1);

    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, true));
    // The finger resting there repeats PRESSING; it sends nothing more.
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, true));
    drain();
    CHECK(bed_readout().find("X 175.0  Y -175.0") != std::string::npos);
    INFO(all_scripts());
    CHECK(xy_moves(client_) == 2);
    CHECK(all_scripts().find(" Y-174.979996 ") != std::string::npos);

    // Released where the last target already went: no third move.
    panel.handle_bed_touch(helix::BedTouch::Released, area, far_point(area, true, true));
    drain();
    CHECK(xy_moves(client_) == 2);
    CHECK(readout_at_rest());

    // A release past the last streamed point sends it
    panel.handle_bed_touch(helix::BedTouch::Pressed, area, far_point(area, false, false));
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, false));
    drain();
    panel.handle_bed_touch(helix::BedTouch::Released, area, far_point(area, true, true));
    drain();
    INFO(all_scripts());
    CHECK(xy_moves(client_) == 4);
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: a drag from below clearance lifts first, to one height",
                 "[motion][bed-tab]") {
    auto& ps = get_printer_state();
    auto& panel = get_global_motion_panel();
    panel.set_motion_tab(2);
    drain();
    ps.update_from_status({{"gcode_move", {{"gcode_position", {10.0, 10.0, 0.2, 0.0}}}}});
    drain();
    lv_obj_t* area = panel_widget("bed_map_area");

    panel.handle_bed_touch(helix::BedTouch::Pressed, area, far_point(area, false, false));
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, false));
    drain();
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, true));
    drain();
    panel.handle_bed_touch(helix::BedTouch::Released, area, far_point(area, false, true));
    drain();

    // Every move of the gesture carries the one lift height decided at its
    // start, so a coalesced replacement can never drop it; the mock acks
    // without moving the commanded Z, which a per-move decision would misread.
    const std::string scripts = all_scripts();
    INFO(scripts);
    CHECK(xy_moves(client_) == 3);
    const auto lift = scripts.find("G0 Z5");
    REQUIRE(lift != std::string::npos);
    CHECK(lift < scripts.find("G0 X"));
    size_t z_lines = 0;
    for (size_t at = scripts.find("G0 Z"); at != std::string::npos;
         at = scripts.find("G0 Z", at + 1)) {
        CHECK(scripts.compare(at, 6, "G0 Z5 ") == 0);
        ++z_lines;
    }
    CHECK(z_lines == 3);
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: unhomed hides the marker, offers Home, takes no touch",
                 "[motion][bed-tab]") {
    auto& ps = get_printer_state();
    auto& panel = get_global_motion_panel();
    panel.set_motion_tab(2);
    drain();
    lv_obj_t* area = panel_widget("bed_map_area");
    lv_obj_t* marker = panel_widget("bed_map_marker");
    lv_obj_t* home = panel_widget("bed_map_home");
    CHECK_FALSE(lv_obj_is_hidden(marker));
    CHECK(lv_obj_is_hidden(home));

    // Z unknown counts too: no lift can be computed
    for (const char* homed : {"z", "xy", ""}) {
        CAPTURE(homed);
        ps.update_from_status(ready_status(homed));
        drain();
        CHECK(lv_obj_is_hidden(marker));
        CHECK_FALSE(lv_obj_is_hidden(home));
        panel.handle_bed_touch(helix::BedTouch::Pressed, area, far_point(area, false, false));
        panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, true));
        panel.handle_bed_touch(helix::BedTouch::Released, area, far_point(area, true, true));
        drain();
        INFO(all_scripts());
        CHECK(client_.gcode_script_history().empty());
    }
    CHECK(lv_obj_has_state(area, LV_STATE_DISABLED));

    click(home);
    CHECK(all_scripts().find("G28") != std::string::npos);
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: a print disables the tab and the plate",
                 "[motion][bed-tab]") {
    auto& ps = get_printer_state();
    auto& panel = get_global_motion_panel();
    panel.set_motion_tab(2);
    drain();
    lv_obj_t* pill = panel_widget("motion_tab_bed");
    lv_obj_t* area = panel_widget("bed_map_area");
    CHECK_FALSE(lv_obj_has_state(pill, LV_STATE_DISABLED));

    ps.update_from_status({{"print_stats", {{"state", "printing"}}}});
    drain();
    CHECK(lv_obj_has_state(pill, LV_STATE_DISABLED));
    CHECK(lv_obj_has_state(panel_widget("header_tab_bed"), LV_STATE_DISABLED));
    CHECK(lv_obj_has_state(area, LV_STATE_DISABLED));

    // The backstop: a touch delivered anyway moves nothing.
    bed_tap(area, far_point(area, false, false));
    CHECK(all_scripts().empty());
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: Cleared shows while a part may be on the bed",
                 "[motion][bed-tab][xml]") {
    ScopedPartOnBed part(38.0);
    // The panel's XML binds bed_occupied when it is built, so rebuild it with the
    // state's subjects registered, as the app does (the session creates them first).
    helix::ui::destroy_static_panels();
    drain();
    REQUIRE(get_global_motion_panel().show(lv_screen_active()));
    drain();
    get_global_motion_panel().set_motion_tab(2);
    drain();
    lv_subject_t* occupied = lv_xml_get_subject(nullptr, "bed_occupied");
    REQUIRE(occupied != nullptr);
    lv_obj_t* cleared = panel_widget("bed_map_cleared");
    CHECK(lv_subject_get_int(occupied) == 1);
    CHECK_FALSE(lv_obj_is_hidden(cleared));

    click(cleared);
    // A dismissed question clears nothing; only a yes does.
    helix::test::dismiss_top_modal();
    CHECK(lv_subject_get_int(occupied) == 1);
    click(cleared);
    helix::test::answer_top_modal("btn_primary");

    CHECK(lv_subject_get_int(occupied) == 0);
    CHECK(lv_obj_is_hidden(cleared));
    // The lift falls back to the plain clearance (commanded Z 10 is above it).
    CHECK(bed_readout().find("last print") == std::string::npos);
    CHECK(client_.gcode_script_history().empty());
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: the XML wires a real pointer drag to the panel",
                 "[motion][bed-tab][xml]") {
    get_global_motion_panel().set_motion_tab(2);
    drain();
    lv_obj_t* area = panel_widget("bed_map_area");
    lv_area_t c;
    lv_obj_get_coords(area, &c);
    UITest::init(lv_screen_active());

    // Through LVGL's own input pipeline: a misspelled trigger or callback name
    // in motion_bed_map.xml leaves this drag moving nothing.
    UITest::press_at(c.x1 + 2, c.y1 + 2);
    UITest::press_at((c.x1 + c.x2) / 2, (c.y1 + c.y2) / 2);
    drain();
    CHECK(bed_readout().find("X ") != std::string::npos);
    UITest::press_at(c.x2 - 2, c.y2 - 2);
    UITest::release();
    drain();
    UITest::cleanup();

    INFO(all_scripts());
    CHECK(xy_moves(client_) >= 2);
    CHECK(all_scripts().find(" Y-174.979996 ") != std::string::npos);
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: the surface stays live while the toolhead reports busy",
                 "[motion][bed-tab]") {
    get_global_motion_panel().set_motion_tab(2);
    drain();
    lv_obj_t* area = panel_widget("bed_map_area");

    // idle_timeout reads Printing during any move, the drag's own included; a
    // surface disabled by it stops receiving the drag that caused it.
    get_printer_state().update_from_status({{"idle_timeout", {{"state", "Printing"}}}});
    drain();
    CHECK_FALSE(lv_obj_has_state(area, LV_STATE_DISABLED));
    get_printer_state().update_from_status({{"idle_timeout", {{"state", "Ready"}}}});
    drain();
}

TEST_CASE_METHOD(MoveTabFixture,
                 "bed tab: no gesture starts while another operation holds the head",
                 "[motion][bed-tab]") {
    get_global_motion_panel().set_motion_tab(2);
    drain();
    lv_obj_t* area = panel_widget("bed_map_area");

    // A manual probe session holds the head absolutely: no recent app motion
    // can excuse it the way it excuses idle_timeout.
    lv_subject_t* probe = get_printer_state().calibration_state().get_manual_probe_active_subject();
    lv_subject_set_int(probe, 1);
    REQUIRE(get_printer_state().is_external_blocking_operation_active());
    auto& panel = get_global_motion_panel();
    panel.handle_bed_touch(helix::BedTouch::Pressed, area, far_point(area, false, false));
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, true));
    drain();
    // The finger is not tracked at all: no target under it, nothing sent.
    CHECK(bed_readout().empty());
    panel.handle_bed_touch(helix::BedTouch::Released, area, far_point(area, true, true));
    lv_subject_set_int(probe, 0);
    drain();

    CHECK(xy_moves(client_) == 0);
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: a drag sample replacing a pending one keeps the lift",
                 "[motion][bed-tab]") {
    HoldingAPI held_api{client_, get_printer_state()};
    set_moonraker_api(&held_api);
    auto& moves = held_api.holding_.held;
    auto& panel = get_global_motion_panel();
    panel.set_motion_tab(2);
    get_printer_state().update_from_status(
        {{"gcode_move", {{"gcode_position", {10.0, 10.0, 0.2, 0.0}}}}});
    drain();
    lv_obj_t* area = panel_widget("bed_map_area");

    panel.handle_bed_touch(helix::BedTouch::Pressed, area, far_point(area, false, false));
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, false));
    REQUIRE(moves.size() == 1); // in flight, carrying the lift
    REQUIRE(moves[0].target.z.has_value());
    // Two more samples while it is in flight: the second replaces the first
    // pending one wholesale.
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, true));
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, false, true));
    REQUIRE(moves.size() == 1);

    moves[0].on_success();
    drain();
    REQUIRE(moves.size() == 2);
    // The flushed target is the latest sample, still at the gesture's lift Z.
    CHECK(moves[1].target.x == Catch::Approx(-174.98));
    REQUIRE(moves[1].target.z.has_value());
    CHECK(*moves[1].target.z == Catch::Approx(*moves[0].target.z));

    panel.handle_bed_touch(helix::BedTouch::Released, area, far_point(area, false, true));
    set_moonraker_api(&api_);
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: a queued sample dies when the gate closes",
                 "[motion][bed-tab]") {
    // Nav disabled, or a probe session started elsewhere, which leaves nav enabled
    // and motion unblocked, so only the plate's own gate can stop the queued target.
    const bool probe_takes_head = GENERATE(false, true);
    CAPTURE(probe_takes_head);
    HoldingAPI held_api{client_, get_printer_state()};
    set_moonraker_api(&held_api);
    auto& moves = held_api.holding_.held;
    auto& panel = get_global_motion_panel();
    panel.set_motion_tab(2);
    drain();
    lv_obj_t* area = panel_widget("bed_map_area");

    panel.handle_bed_touch(helix::BedTouch::Pressed, area, far_point(area, false, false));
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, false));
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, true));
    REQUIRE(moves.size() == 1);

    lv_subject_t* probe = get_printer_state().calibration_state().get_manual_probe_active_subject();
    if (probe_takes_head) {
        lv_subject_set_int(probe, 1);
        REQUIRE(get_printer_state().is_external_blocking_operation_active());
    } else {
        lv_subject_set_int(get_printer_state().network_state().get_nav_buttons_enabled_subject(),
                           0);
        drain();
    }
    moves[0].on_success();
    drain();
    CHECK(moves.size() == 1);

    lv_subject_set_int(probe, 0);
    panel.handle_bed_touch(probe_takes_head ? helix::BedTouch::Lost : helix::BedTouch::Released,
                           area, far_point(area, true, true));
    set_moonraker_api(&api_);
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: a tap lifts above a part still on the bed",
                 "[motion][bed-tab]") {
    ScopedPartOnBed part(38.0);
    get_global_motion_panel().set_motion_tab(2);
    drain();
    lv_obj_t* area = panel_widget("bed_map_area");
    // The default 5mm clearance over a 38mm part.
    CHECK(bed_readout().find("will lift to 43mm: last print is 38mm tall") != std::string::npos);

    bed_tap(area, far_point(area, false, false));

    const std::string scripts = all_scripts();
    INFO(scripts);
    const auto lift = scripts.find("Z43");
    const auto travel = scripts.find("G0 X-174.97");
    REQUIRE(lift != std::string::npos);
    REQUIRE(travel != std::string::npos);
    CHECK(lift < travel);
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: a part too tall to clear refuses the move",
                 "[motion][bed-tab]") {
    // Z travel is 275mm; a 274.5mm part leaves under 1mm above it.
    ScopedPartOnBed part(274.5);
    get_global_motion_panel().set_motion_tab(2);
    drain();
    lv_obj_t* area = panel_widget("bed_map_area");
    // Warned before any tap, as the home widget's plate warns.
    CHECK(bed_readout() == helix::part_too_tall_text());

    bed_tap(area, far_point(area, false, false));
    auto& panel = get_global_motion_panel();
    panel.handle_bed_touch(helix::BedTouch::Pressed, area, far_point(area, false, false));
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, true));
    panel.handle_bed_touch(helix::BedTouch::Released, area, far_point(area, true, false));
    drain();

    INFO(all_scripts());
    CHECK(client_.gcode_script_history().empty());
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: a refused move ends the stream for that gesture",
                 "[motion][bed-tab]") {
    HoldingAPI held_api{client_, get_printer_state()};
    set_moonraker_api(&held_api);
    auto& moves = held_api.holding_.held;
    auto& panel = get_global_motion_panel();
    panel.set_motion_tab(2);
    drain();
    lv_obj_t* area = panel_widget("bed_map_area");

    panel.handle_bed_touch(helix::BedTouch::Pressed, area, far_point(area, false, false));
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, false));
    REQUIRE(moves.size() == 1);
    MoonrakerError err;
    err.message = "Move out of range";
    moves[0].on_error(err);
    drain();

    // Every later sample would be refused the same way, one toast each.
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, true));
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, false, true));
    panel.handle_bed_touch(helix::BedTouch::Released, area, far_point(area, false, true));
    drain();
    CHECK(moves.size() == 1);

    // The next gesture starts clean.
    bed_tap(area, far_point(area, true, true));
    CHECK(moves.size() == 2);
    set_moonraker_api(&api_);
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: leaving the panel ends the gesture in progress",
                 "[motion][bed-tab]") {
    auto& panel = get_global_motion_panel();
    panel.set_motion_tab(2);
    drain();
    lv_obj_t* area = panel_widget("bed_map_area");

    panel.handle_bed_touch(helix::BedTouch::Pressed, area, far_point(area, false, false));
    panel.handle_bed_touch(helix::BedTouch::Pressing, area, far_point(area, true, false));
    drain();
    REQUIRE(xy_moves(client_) == 1);
    REQUIRE(bed_readout().find("X ") != std::string::npos);

    panel.on_deactivating(DeactivateReason::NavigateAway);
    drain();
    CHECK(readout_at_rest());

    // A release the panel never saw the press for moves nothing.
    panel.handle_bed_touch(helix::BedTouch::Released, area, far_point(area, true, true));
    drain();
    CHECK(xy_moves(client_) == 1);
}

TEST_CASE_METHOD(MoveTabFixture, "bed tab: at rest the readout repeats no position",
                 "[motion][bed-tab]") {
    auto& ps = get_printer_state();
    get_global_motion_panel().set_motion_tab(2);
    drain();
    // The header shows where the head is; above clearance there is nothing to say.
    CHECK(bed_readout().empty());
    // The empty label still holds its line, so the plate does not jump.
    lv_obj_update_layout(lv_screen_active());
    CHECK(lv_obj_get_height(panel_widget("bed_map_readout")) > 0);

    ps.update_from_status({{"gcode_move", {{"gcode_position", {158.6, 104.0, 0.2, 0.0}}}}});
    drain();
    CHECK(bed_readout() == "Z 0.20, will lift to 5mm");

    ps.update_from_status(ready_status("xy"));
    drain();
    CHECK(bed_readout() == "Home all axes to use the map");
}

// The Z jog floor: a Z jog never ends below Z 0, whatever position_min allows

namespace {

/// An Ender-3 V3 Plus style envelope: position_min -5 lets Klipper go 5mm into
/// the bed. The head sits at @p z.
void reach_below_bed_at(double z) {
    get_printer_state().update_from_status(
        {{"toolhead",
          {{"homed_axes", "xyz"},
           {"axis_minimum", {-175.0, -175.0, -5.0, 0.0}},
           {"axis_maximum", {175.0, 175.0, 275.0, 0.0}}}},
         {"gcode_move", {{"gcode_position", {10.0, 10.0, z, 0.0}}}}});
    MoveTabFixture::drain();
}

struct WarningLog {
    WarningLog() {
        helix::ui::set_test_notification_warning_hook(
            [this](const std::string& msg) { warnings.push_back(msg); });
    }
    ~WarningLog() {
        helix::ui::set_test_notification_warning_hook(nullptr);
    }
    bool floor_warned() const {
        for (const auto& w : warnings) {
            if (w.find("below 0") != std::string::npos) {
                return true;
            }
        }
        return false;
    }
    std::vector<std::string> warnings;
};

} // namespace

TEST_CASE_METHOD(MoveTabFixture, "motion: Z down at Z 0 is refused whole with a warning",
                 "[motion][z-floor]") {
    HoldingAPI held_api{client_, get_printer_state()};
    set_moonraker_api(&held_api);
    auto& motion = held_api.holding_;
    auto& panel = get_global_motion_panel();
    panel.set_jog_mode(helix::JogMode::Coarse);
    reach_below_bed_at(0.0);
    WarningLog log;

    CHECK_FALSE(panel.handle_jog_button("z_down_large"));
    CHECK(motion.held.empty());
    CHECK(log.floor_warned());
    // The buttons show it: down is disabled at the floor, up is not.
    CHECK(lv_obj_has_state(panel_widget("z_down_large"), LV_STATE_DISABLED));
    CHECK_FALSE(lv_obj_has_state(panel_widget("z_up_large"), LV_STATE_DISABLED));

    // Up from the floor moves the full step.
    REQUIRE(panel.handle_jog_button("z_up_large"));
    REQUIRE(motion.held_relative.size() == 1);
    CHECK(motion.held_relative[0].dz > 0.0);
    set_moonraker_api(&api_);
}

TEST_CASE_METHOD(MoveTabFixture, "motion: on a bed-moves printer the floor guards the up arrow",
                 "[motion][z-floor]") {
    HoldingAPI held_api{client_, get_printer_state()};
    set_moonraker_api(&held_api);
    auto& motion = held_api.holding_;
    auto& panel = get_global_motion_panel();
    panel.set_jog_mode(helix::JogMode::Coarse);
    lv_subject_set_int(get_printer_state().capabilities_state().subject(Capability::BedMoves), 1);
    reach_below_bed_at(0.0);
    WarningLog log;

    // Screen-up raises the bed toward the nozzle: G-code Z-, refused at Z 0.
    CHECK_FALSE(panel.handle_jog_button("z_up_large"));
    CHECK(motion.held.empty());
    CHECK(log.floor_warned());
    REQUIRE(panel.handle_jog_button("z_down_large"));
    REQUIRE(motion.held_relative.size() == 1);
    CHECK(motion.held_relative[0].dz > 0.0);

    lv_subject_set_int(get_printer_state().capabilities_state().subject(Capability::BedMoves), 0);
    drain();
    set_moonraker_api(&api_);
}

TEST_CASE_METHOD(MoveTabFixture,
                 "motion: queued, acked, reported and offset-shifted Z jogs count toward the floor",
                 "[motion][bed-tab][z-floor]") {
    HoldingAPI held_api{client_, get_printer_state()};
    set_moonraker_api(&held_api);
    auto& motion = held_api.holding_;
    auto& panel = get_global_motion_panel();
    panel.set_jog_mode(helix::JogMode::Coarse); // Z steps 10mm
    WarningLog log;

    SECTION("in flight, then acked, then reported") {
        // A step that would cross Z 0 is refused, not trimmed to it
        reach_below_bed_at(5.0);
        CHECK_FALSE(panel.handle_jog_button("z_down_large"));
        CHECK(motion.held.empty());
        CHECK(log.floor_warned());

        // The first press ends at Z 0 and stays unacked; the second would end at -10
        reach_below_bed_at(10.0);
        REQUIRE(panel.handle_jog_button("z_down_large"));
        REQUIRE(motion.held.size() == 1);
        REQUIRE(*motion.held[0].target.z == Catch::Approx(0.0));
        CHECK_FALSE(panel.handle_jog_button("z_down_large"));

        // Klipper acks on queue: nothing was queued behind the move, and
        // gcode_position still reads 10
        motion.held[0].on_success();
        drain();
        CHECK_FALSE(panel.handle_jog_button("z_down_large"));
        CHECK(motion.held.size() == 1);

        // The next report settles it: something else raised the head to 30
        reach_below_bed_at(30.0);
        REQUIRE(panel.handle_jog_button("z_down_large"));
        REQUIRE(motion.held.size() == 2);
        CHECK(*motion.held[1].target.z == Catch::Approx(20.0));

        // A report ahead of its ack is not counted twice
        reach_below_bed_at(20.0);
        motion.held[1].on_success();
        drain();
        REQUIRE(panel.handle_jog_button("z_down_large"));
        REQUIRE(motion.held.size() == 3);
        CHECK(*motion.held[2].target.z == Catch::Approx(10.0));
    }
    SECTION("the readout and every lift start from a frame that beat its ack") {
        panel.set_motion_tab(2);
        get_printer_state().update_from_status(
            {{"gcode_move", {{"gcode_position", {10.0, 10.0, 12.0, 0.0}}}}});
        drain();
        REQUIRE(panel.handle_jog_button("z_down_large"));
        REQUIRE(motion.held.size() == 1);
        REQUIRE(*motion.held[0].target.z == Catch::Approx(2.0));
        get_printer_state().update_from_status(
            {{"gcode_move", {{"gcode_position", {10.0, 10.0, 2.0, 0.0}}}}});
        drain();
        motion.held[0].on_success();
        drain();

        CHECK(bed_readout().find("Z 2.00, will lift to 5mm") != std::string::npos);
        panel.park_over_plate();
        REQUIRE(motion.held.size() == 2);
        REQUIRE(motion.held[1].target.z.has_value());
        CHECK(*motion.held[1].target.z == Catch::Approx(12.0));
    }
    SECTION("a tap behind a pending target starts after the move in flight") {
        reach_below_bed_at(15.0);
        REQUIRE(panel.handle_jog_button("z_down_large")); // in flight: 15 -> 5
        REQUIRE(motion.held.size() == 1);
        panel.request_axis_target('z', 40.0); // pending behind it
        // The tap discards the pending Z 40, so it starts from 5 and would end at -5
        CHECK_FALSE(panel.handle_jog_button("z_down_large"));
        CHECK(log.floor_warned());
    }
    SECTION("a G-code offset change drops the commanded Z") {
        reach_below_bed_at(15.0);
        REQUIRE(panel.handle_jog_button("z_down_large")); // in flight: 15 -> 5
        REQUIRE(motion.held.size() == 1);
        // Every reported Z moves with the offset, so the counted move no longer says
        // where the head is
        lv_subject_set_int(get_printer_state().motion_state().get_gcode_z_offset_subject(), 50);
        reach_below_bed_at(14.5);
        CHECK(panel.handle_jog_button("z_down_large"));
        CHECK(log.warnings.empty());
    }
    set_moonraker_api(&api_);
}

// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_bed_mesh_tile.cpp
 * @brief The bed mesh tile's wiring of bed_mesh_tile_layout.h to real fonts and XML: parts per
 *        rung, texts, canvas feeding and what its buttons send.
 */

#include "ui_bed_mesh.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "../test_helpers/tile_boxes.h"
#include "app_globals.h"
#include "bed_mesh_state.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/bed_mesh_tile_widget.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::test::Box;
using helix::test::kCell;
using helix::test::kColumn;
using helix::test::kFull;
using helix::test::kGlance;
using helix::test::kLarge;
using helix::test::kStrip;
using helix::test::kWide;

namespace {

BedMeshProfile make_profile(float spread, const char* name = "default", int n = 5) {
    BedMeshProfile p;
    p.name = name;
    for (int r = 0; r < n; ++r) {
        std::vector<float> row;
        for (int c = 0; c < n; ++c) {
            // a plane tilted across the bed, so the extremes sit in opposite corners
            row.push_back(spread * (static_cast<float>(r + c) / static_cast<float>(2 * (n - 1))));
        }
        p.probed_matrix.push_back(row);
    }
    p.x_count = p.y_count = n;
    p.mesh_min[0] = p.mesh_min[1] = 20.0f;
    p.mesh_max[0] = p.mesh_max[1] = 200.0f;
    return p;
}

struct BedMeshTileFixture : public LVGLUITestFixture {
    BedMeshTileFixture()
        : mock(MoonrakerClientMock::PrinterType::VORON_24), mock_api(mock, state()) {
        state().set_klippy_state_sync(KlippyState::READY);
        mock.connect("ws://mock/websocket", []() {}, []() {});
        previous_api = get_moonraker_api();
        set_moonraker_api(&mock_api);

        BedMeshState::instance().deinit_subjects();
        BedMeshState::instance().init_subjects();
        // A calibration a previous case left in flight is not this case's.
        StaticSubjectRegistry::instance().deinit_one("BedMeshTileModelSubjects");
        PanelWidgetManager::instance().init_widget_subjects();
        set_bed_mesh_tile_full_tier_for_test(true);
        set_bed_mesh_tile_open_hook_for_test([this]() { ++opened; });
        reset_state();
        sentinel();
    }
    ~BedMeshTileFixture() override {
        set_bed_mesh_tile_open_hook_for_test({});
        set_bed_mesh_tile_full_tier_for_test(std::nullopt);
        set_print_active(false);
        set_machine_blocked(false);
        set_moonraker_api(previous_api);
        mock.stop_temperature_simulation();
        mock.disconnect();
        BedMeshState::instance().deinit_subjects();
        drain();
    }

    void reset_state() {
        set_print_active(false);
        set_machine_blocked(false);
        BedMeshState::instance().apply(nullptr, 0);
        lv_subject_set_string(state().motion_state().get_homed_axes_subject(), "xyz");
        drain();
    }
    void load_mesh(float spread, int profiles = 2, const char* name = "default") {
        const BedMeshProfile p = make_profile(spread, name);
        BedMeshState::instance().apply(&p, profiles);
        drain();
    }
    void clear_mesh(int profiles = 0) {
        BedMeshState::instance().apply(nullptr, profiles);
        drain();
    }
    void set_print_active(bool on) {
        lv_subject_set_int(state().print_state().get_print_active_subject(), on ? 1 : 0);
        drain();
    }
    void set_machine_blocked(bool on) {
        lv_subject_set_int(state().print_state().get_machine_motion_blocked_subject(), on ? 1 : 0);
        drain();
    }
    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    /// A gcode no action sends, so "nothing was sent" is distinguishable.
    void sentinel() {
        mock_api.execute_gcode("M117 sentinel", nullptr, nullptr);
        REQUIRE(last_sent() == "M117 sentinel");
    }
    std::string last_sent() const {
        return mock.last_send_script();
    }
    void tap(lv_obj_t* obj) {
        lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
    }

    MoonrakerClientMock mock;
    MoonrakerAPI mock_api;
    IMoonrakerAPI* previous_api = nullptr;
    int opened = 0;
};

using Harness = PanelWidgetHarness<BedMeshTileWidget>;

int subject_int(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

std::string subject_text(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_string(subject);
}

int rung() {
    return subject_int("bed_mesh_tile_rung");
}

lv_obj_t* part(Harness& h, const char* name) {
    lv_obj_t* obj = h.child(name);
    REQUIRE(obj != nullptr);
    return obj;
}

bool hidden(lv_obj_t* obj) {
    return lv_obj_is_hidden(obj);
}

/// Whether an object draws: it and every ancestor up to the widget root is unhidden.
bool shown(lv_obj_t* obj) {
    for (lv_obj_t* o = obj; o != nullptr; o = lv_obj_get_parent(o)) {
        if (hidden(o))
            return false;
    }
    return true;
}

} // namespace

TEST_CASE_METHOD(BedMeshTileFixture,
                 "bed_mesh_tile: with no mesh a box draws the same parts whatever it was before",
                 "[widget_size][bed_mesh_tile]") {
    Harness h(test_screen(), "bed_mesh_tile", state());
    CHECK(h.unsettled_boxes(box_sweep(114, 114, 40, 240)) == std::vector<std::string>{});
    CHECK(h.unsettled_boxes(box_sweep(234, 234, 40, 240)) == std::vector<std::string>{});
    CHECK(h.unsettled_boxes(box_sweep(20, 300, 113, 113)) == std::vector<std::string>{});
}

TEST_CASE_METHOD(BedMeshTileFixture,
                 "bed_mesh_tile: each box lands on its rung and shows its parts",
                 "[widget_size][bed_mesh_tile]") {
    struct Row {
        Box box;
        bool mesh;
        std::vector<const char*> drawn, absent; // parts, without the bed_mesh_tile_ prefix
    };
    const std::vector<Row> rows = {
        // With no mesh the heatmap gives way to a glyph.
        {kGlance, false, {"glyph_off"}, {"glyph", "glyph_empty", "slot", "range", "empty_text"}},
        // Strip and Column would draw what Glance does, so a half cell is Glance.
        {{kStrip.w, kStrip.h, SizeRung::Glance},
         false,
         {"glyph_off"},
         {"glyph", "glyph_empty", "slot", "range", "empty_text"}},
        {{kColumn.w, kColumn.h, SizeRung::Glance},
         false,
         {"glyph_off"},
         {"glyph", "glyph_empty", "slot", "range", "empty_text"}},
        {kCell,
         false,
         {"glyph_empty", "empty_text"},
         {"glyph_off", "slot", "details", "scale", "footer"}},
        {kWide,
         false,
         {"glyph_empty", "empty_text"},
         {"glyph_off", "slot", "details", "scale", "footer"}},
        {kFull,
         false,
         {"glyph_empty", "empty_text"},
         {"glyph_off", "slot", "details", "scale", "footer"}},
        {kGlance, true, {"glyph", "range"}, {"slot", "glyph_off", "details", "scale", "footer"}},
        {kStrip, true, {"slot", "range"}, {"glyph", "details", "scale", "footer"}},
        {kColumn, true, {"slot", "range"}, {"glyph", "details", "scale", "footer"}},
        {kCell, true, {"slot", "range"}, {"glyph", "details", "scale", "footer"}},
        {kWide, true, {"slot", "details"}, {"range", "scale", "footer"}},
        {kFull, true, {"slot", "scale", "footer"}, {"range", "details", "actions", "empty_text"}},
        {kLarge, true, {"slot", "scale", "footer"}, {"range", "details", "actions", "empty_text"}},
    };
    Harness h(test_screen(), "bed_mesh_tile", state());
    bool loaded = false;
    for (const Row& row : rows) {
        CAPTURE(row.box.w, row.box.h, row.mesh);
        if (row.mesh && !loaded) {
            load_mesh(0.10f);
            loaded = true;
        }
        h.resize(1, 1, row.box.w, row.box.h);
        CHECK(rung() == static_cast<int>(row.box.rung));
        const auto check = [&](const char* name, bool drawn) {
            const std::string full = std::string("bed_mesh_tile_") + name;
            INFO(full);
            CHECK(shown(part(h, full.c_str())) == drawn);
        };
        for (const char* name : row.drawn) {
            check(name, true);
        }
        for (const char* name : row.absent) {
            check(name, false);
        }
    }
}

TEST_CASE_METHOD(
    BedMeshTileFixture,
    "bed_mesh_tile: Calibrate and Load profile show only on an idle printer with no mesh",
    "[widget_size][bed_mesh_tile]") {
    clear_mesh(2);
    Harness h(test_screen(), "bed_mesh_tile", state());

    for (const Box b : {kCell, kWide}) {
        h.resize(1, 1, b.w, b.h);
        CHECK_FALSE(shown(part(h, "bed_mesh_tile_actions")));
    }

    h.resize(1, 1, kFull.w, kFull.h);
    CHECK(shown(part(h, "bed_mesh_tile_calibrate")));
    CHECK(shown(part(h, "bed_mesh_tile_load")));

    // A print hides them and re-decides the rung.
    set_print_active(true);
    CHECK_FALSE(shown(part(h, "bed_mesh_tile_actions")));
    CHECK(shown(part(h, "bed_mesh_tile_empty_text")));
    set_print_active(false);
    CHECK(shown(part(h, "bed_mesh_tile_actions")));

    // No stored profile: there is nothing to load.
    clear_mesh(0);
    CHECK(shown(part(h, "bed_mesh_tile_calibrate")));
    CHECK_FALSE(shown(part(h, "bed_mesh_tile_load")));

    // A mesh that is loaded needs neither.
    load_mesh(0.10f);
    CHECK_FALSE(shown(part(h, "bed_mesh_tile_actions")));
}

TEST_CASE_METHOD(BedMeshTileFixture, "bed_mesh_tile: the texts follow the mesh",
                 "[widget_size][bed_mesh_tile]") {
    load_mesh(0.10f, 3, "adaptive");
    Harness h(test_screen(), "bed_mesh_tile", state());

    h.resize(1, 1, 55, 54);
    CHECK(subject_text("bed_mesh_tile_range_text") == "0.10");
    h.resize(1, 1, 114, 113);
    CHECK(subject_text("bed_mesh_tile_range_text") == "0.100");
    CHECK(subject_text("bed_mesh_tile_extent_text") == "0.00..0.10");
    CHECK(subject_text("bed_mesh_tile_scale_low_text") == "0.00");
    CHECK(subject_text("bed_mesh_tile_scale_high_text") == "0.10");
    CHECK(subject_text("bed_mesh_tile_count_text") == "3 profiles");

    load_mesh(0.40f, 1, "cold");
    CHECK(subject_text("bed_mesh_tile_range_text") == "0.400");
    CHECK(subject_text("bed_mesh_tile_count_text") == "1 profile");

    clear_mesh(0);
    CHECK(subject_text("bed_mesh_tile_range_text").empty());
    CHECK(subject_text("bed_mesh_tile_extent_text").empty());
}

TEST_CASE_METHOD(BedMeshTileFixture, "bed_mesh_tile: flatness status tints the range",
                 "[widget_size][bed_mesh_tile]") {
    load_mesh(0.10f);
    Harness h(test_screen(), "bed_mesh_tile", state());
    h.resize(1, 1, 114, 113);
    const auto range_color = [&] {
        return lv_obj_get_style_text_color(part(h, "bed_mesh_tile_range"), LV_PART_MAIN);
    };

    CHECK(subject_int("bed_mesh_tile_status") == 0);
    CHECK(lv_color_eq(range_color(), theme_manager_get_color("success")));
    load_mesh(0.20f);
    CHECK(subject_int("bed_mesh_tile_status") == 1);
    CHECK(lv_color_eq(range_color(), theme_manager_get_color("warning")));
    load_mesh(0.50f);
    CHECK(subject_int("bed_mesh_tile_status") == 2);
    CHECK(lv_color_eq(range_color(), theme_manager_get_color("danger")));
    clear_mesh(0);
    CHECK(subject_int("bed_mesh_tile_status") == 0);
}

TEST_CASE_METHOD(BedMeshTileFixture,
                 "bed_mesh_tile: the canvas is static, 2D below Large, fed once per mesh",
                 "[widget_size][bed_mesh_tile]") {
    load_mesh(0.10f);
    Harness h(test_screen(), "bed_mesh_tile", state());
    h.resize(1, 1, kFull.w, kFull.h);
    lv_obj_t* map = part(h, "bed_mesh_tile_map");

    CHECK_FALSE(ui_bed_mesh_is_async_mode(map));
    CHECK(ui_bed_mesh_has_data(map));
    CHECK(ui_bed_mesh_get_render_mode(map) == BedMeshRenderMode::Force2D);
    // A static canvas draws nothing interactive: it takes no press, so a tap reaches the tile.
    CHECK_FALSE(lv_obj_is_clickable(map));

    tap(map);
    CHECK(opened == 1);
}

TEST_CASE_METHOD(BedMeshTileFixture,
                 "bed_mesh_tile: the canvas renders once per mesh and per size, not per tick",
                 "[widget_size][bed_mesh_tile]") {
    load_mesh(0.10f);
    Harness h(test_screen(), "bed_mesh_tile", state());
    h.resize(1, 1, kFull.w, kFull.h);
    lv_obj_t* map = part(h, "bed_mesh_tile_map");
    const auto draw = [&] {
        lv_obj_invalidate(map);
        lv_refr_now(nullptr);
    };

    draw();
    CHECK(ui_bed_mesh_static_render_count(map) == 1);
    draw();
    draw();
    CHECK(ui_bed_mesh_static_render_count(map) == 1);

    // Readings that are not a new mesh do not re-feed it.
    set_print_active(true);
    set_print_active(false);
    draw();
    CHECK(ui_bed_mesh_static_render_count(map) == 1);

    load_mesh(0.30f, 2, "cold");
    draw();
    CHECK(ui_bed_mesh_static_render_count(map) == 2);

    h.resize(1, 1, kWide.w, kWide.h);
    draw();
    CHECK(ui_bed_mesh_static_render_count(map) == 3);

    // The bed outline arriving does.
    lv_subject_t* version = mock_api.get_build_volume_version_subject();
    lv_subject_set_int(version, lv_subject_get_int(version) + 1);
    drain();
    draw();
    CHECK(ui_bed_mesh_static_render_count(map) == 4);
}

TEST_CASE_METHOD(BedMeshTileFixture,
                 "bed_mesh_tile: Large draws 3D on a full-tier board and 2D elsewhere",
                 "[widget_size][bed_mesh_tile]") {
    load_mesh(0.10f);
    {
        Harness h(test_screen(), "bed_mesh_tile", state());
        h.resize(1, 1, kLarge.w, kLarge.h);
        CHECK(ui_bed_mesh_get_render_mode(part(h, "bed_mesh_tile_map")) ==
              BedMeshRenderMode::Force3D);
        h.resize(1, 1, kFull.w, kFull.h);
        CHECK(ui_bed_mesh_get_render_mode(part(h, "bed_mesh_tile_map")) ==
              BedMeshRenderMode::Force2D);
    }
    set_bed_mesh_tile_full_tier_for_test(false);
    {
        Harness h(test_screen(), "bed_mesh_tile", state());
        h.resize(1, 1, kLarge.w, kLarge.h);
        REQUIRE(rung() == static_cast<int>(SizeRung::Large));
        CHECK(ui_bed_mesh_get_render_mode(part(h, "bed_mesh_tile_map")) ==
              BedMeshRenderMode::Force2D);
    }
}

TEST_CASE_METHOD(BedMeshTileFixture,
                 "bed_mesh_tile: a calibration from one copy refuses the other's Calibrate",
                 "[widget_size][bed_mesh_tile][multi_instance][actions]") {
    clear_mesh(0);
    Harness first(test_screen(), "bed_mesh_tile", state());
    Harness second(test_screen(), "bed_mesh_tile:2", state());
    first.resize(1, 1, kFull.w, kFull.h);
    second.resize(1, 1, kFull.w, kFull.h);

    tap(part(first, "bed_mesh_tile_calibrate"));
    REQUIRE(last_sent().find("BED_MESH_CALIBRATE") != std::string::npos);
    CHECK(second.widget().calibrating());
    CHECK_FALSE(shown(part(second, "bed_mesh_tile_calibrate")));

    sentinel();
    tap(part(second, "bed_mesh_tile_calibrate"));
    CHECK(last_sent() == "M117 sentinel");

    // The finished mesh frees both.
    load_mesh(0.10f);
    CHECK_FALSE(first.widget().calibrating());
    CHECK_FALSE(second.widget().calibrating());
}

TEST_CASE_METHOD(BedMeshTileFixture,
                 "bed_mesh_tile: a copy removed while homing for its calibration frees the others",
                 "[widget_size][bed_mesh_tile][multi_instance][actions]") {
    clear_mesh(0);
    lv_subject_set_string(state().motion_state().get_homed_axes_subject(), "");
    Harness stays(test_screen(), "bed_mesh_tile:2", state());
    stays.resize(1, 1, kFull.w, kFull.h);
    {
        Harness leaves(test_screen(), "bed_mesh_tile", state());
        leaves.resize(1, 1, kFull.w, kFull.h);
        tap(part(leaves, "bed_mesh_tile_calibrate"));
        REQUIRE(last_sent() == "G28");
        REQUIRE(stays.widget().calibrating());
    }
    // Its calibration can no longer be sent, so nothing is in flight.
    CHECK_FALSE(stays.widget().calibrating());
    CHECK(shown(part(stays, "bed_mesh_tile_calibrate")));
}

TEST_CASE_METHOD(BedMeshTileFixture, "bed_mesh_tile: Load profile opens the panel and not twice",
                 "[widget_size][bed_mesh_tile][actions]") {
    clear_mesh(2);
    Harness h(test_screen(), "bed_mesh_tile", state());
    h.resize(1, 1, kFull.w, kFull.h);
    tap(part(h, "bed_mesh_tile_load"));
    // The button's tap does not bubble into the tile's own tap.
    CHECK(opened == 1);
}

TEST_CASE_METHOD(BedMeshTileFixture,
                 "bed_mesh_tile: Calibrate homes first when the toolhead is not homed",
                 "[widget_size][bed_mesh_tile][actions]") {
    clear_mesh(0);
    lv_subject_set_string(state().motion_state().get_homed_axes_subject(), "");
    Harness h(test_screen(), "bed_mesh_tile", state());
    h.resize(1, 1, kFull.w, kFull.h);

    tap(part(h, "bed_mesh_tile_calibrate"));
    CHECK(opened == 0);
    CHECK(last_sent() == "G28");
}

TEST_CASE_METHOD(
    BedMeshTileFixture,
    "bed_mesh_tile: Calibrate sends nothing while a job holds the machine or it is hidden",
    "[widget_size][bed_mesh_tile][actions]") {
    clear_mesh(0);
    Harness h(test_screen(), "bed_mesh_tile", state());
    h.resize(1, 1, kFull.w, kFull.h);
    CHECK_FALSE(lv_obj_has_state(part(h, "bed_mesh_tile_calibrate"), LV_STATE_DISABLED));
    set_machine_blocked(true);
    CHECK(lv_obj_has_state(part(h, "bed_mesh_tile_calibrate"), LV_STATE_DISABLED));

    // The callback refuses too, whatever the button's state.
    tap(part(h, "bed_mesh_tile_calibrate"));
    CHECK(last_sent() == "M117 sentinel");
    set_machine_blocked(false);
    CHECK_FALSE(lv_obj_has_state(part(h, "bed_mesh_tile_calibrate"), LV_STATE_DISABLED));

    set_print_active(true);
    REQUIRE_FALSE(shown(part(h, "bed_mesh_tile_calibrate")));
    tap(part(h, "bed_mesh_tile_calibrate"));
    CHECK(last_sent() == "M117 sentinel");
    CHECK(opened == 0);
}

TEST_CASE_METHOD(BedMeshTileFixture,
                 "bed_mesh_tile: Calibrate sends once while the probe runs and is hidden meanwhile",
                 "[widget_size][bed_mesh_tile][actions]") {
    clear_mesh(0);
    Harness h(test_screen(), "bed_mesh_tile", state());
    h.resize(1, 1, kFull.w, kFull.h);
    REQUIRE(shown(part(h, "bed_mesh_tile_calibrate")));

    tap(part(h, "bed_mesh_tile_calibrate"));
    REQUIRE(last_sent().find("BED_MESH_CALIBRATE") != std::string::npos);
    CHECK(h.widget().calibrating());
    CHECK(subject_int("bed_mesh_tile_calibrating") == 1);
    CHECK_FALSE(shown(part(h, "bed_mesh_tile_calibrate")));

    sentinel();
    tap(part(h, "bed_mesh_tile_calibrate"));
    CHECK(last_sent() == "M117 sentinel");

    // The finished mesh ends the wait.
    load_mesh(0.10f);
    CHECK_FALSE(h.widget().calibrating());
    CHECK(subject_int("bed_mesh_tile_calibrating") == 0);
}

TEST_CASE_METHOD(
    BedMeshTileFixture,
    "bed_mesh_tile: without the Bed Mesh panel Load profile is gone and taps do nothing",
    "[widget_size][bed_mesh_tile][actions]") {
    set_bed_mesh_tile_panel_available_for_test(false);
    clear_mesh(2);
    Harness h(test_screen(), "bed_mesh_tile", state());
    h.resize(1, 1, kFull.w, kFull.h);

    CHECK(shown(part(h, "bed_mesh_tile_calibrate")));
    CHECK_FALSE(shown(part(h, "bed_mesh_tile_load")));
    tap(part(h, "bed_mesh_tile_load"));
    tap(h.root());
    CHECK(opened == 0);

    set_bed_mesh_tile_panel_available_for_test(std::nullopt);
}

TEST_CASE_METHOD(BedMeshTileFixture,
                 "bed_mesh_tile: a covered home panel skips mesh updates until it returns",
                 "[widget_size][bed_mesh_tile]") {
    load_mesh(0.10f);
    Harness h(test_screen(), "bed_mesh_tile", state());
    h.resize(1, 1, kFull.w, kFull.h);
    lv_obj_t* map = part(h, "bed_mesh_tile_map");
    lv_refr_now(nullptr);
    REQUIRE(ui_bed_mesh_static_render_count(map) == 1);
    const std::string before = subject_text("bed_mesh_tile_range_text");

    h.widget().on_deactivate();
    load_mesh(0.30f, 2, "cold");
    lv_obj_invalidate(map);
    lv_refr_now(nullptr);
    CHECK(ui_bed_mesh_static_render_count(map) == 1);
    CHECK(subject_text("bed_mesh_tile_range_text") == before);

    h.widget().on_activate();
    lv_obj_invalidate(map);
    lv_refr_now(nullptr);
    CHECK(ui_bed_mesh_static_render_count(map) == 2);
    CHECK(subject_text("bed_mesh_tile_range_text") != before);
}

#if HELIX_HAS_BED_MESH_3D
TEST_CASE_METHOD(BedMeshTileFixture,
                 "bed_mesh_tile: after a slow 3D render a rung change does not bring 3D back",
                 "[widget_size][bed_mesh_tile]") {
    load_mesh(0.10f);
    Harness h(test_screen(), "bed_mesh_tile", state());
    h.resize(1, 1, kLarge.w, kLarge.h);
    lv_obj_t* map = part(h, "bed_mesh_tile_map");
    REQUIRE(ui_bed_mesh_get_render_mode(map) == BedMeshRenderMode::Force3D);

    ui_bed_mesh_set_static_render_budget_ms_for_test(0.0001f);
    lv_obj_invalidate(map);
    lv_refr_now(nullptr);
    ui_bed_mesh_set_static_render_budget_ms_for_test(0.0f);
    REQUIRE(ui_bed_mesh_static_3d_banned(map));

    h.resize(1, 1, kFull.w, kFull.h);
    h.resize(1, 1, kLarge.w, kLarge.h);
    CHECK(ui_bed_mesh_get_render_mode(map) == BedMeshRenderMode::Force2D);
}
#endif

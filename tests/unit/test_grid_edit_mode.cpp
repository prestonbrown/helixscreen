// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_breakpoint.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/grid_edit_mode_test_access.h"
#include "../test_helpers/grid_edit_scene.h"
#include "../ui_test_utils.h"
#include "config.h"
#include "grid_edit_mode.h"
#include "grid_layout.h"
#include "panel_widget_config.h"
#include "panel_widget_registry.h"
#include "tap_lockout.h"
#include "theme_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("All registered widgets have valid sizing constraints", "[grid_edit][sizing]") {
    const auto& defs = get_all_widget_defs();
    REQUIRE(defs.size() > 0);

    for (const auto& def : defs) {
        INFO("Widget: " << def.id);
        // Default span must be within min/max range
        CHECK(def.effective_min_colspan() <= def.colspan);
        CHECK(def.colspan <= def.effective_max_colspan());
        CHECK(def.effective_min_rowspan() <= def.rowspan);
        CHECK(def.rowspan <= def.effective_max_rowspan());
        // Min must not exceed max
        CHECK(def.effective_min_colspan() <= def.effective_max_colspan());
        CHECK(def.effective_min_rowspan() <= def.effective_max_rowspan());
    }
}

TEST_CASE_METHOD(XMLTestFixture, "build_default_grid anchors the printer picture at the origin",
                 "[grid]") {
    // build_default_grid() picks its anchor table from the breakpoint subject, which an
    // earlier test may have left anywhere, so pin it and hand it back.
    lv_subject_t* bp_subj = theme_manager_get_breakpoint_subject();
    const int prev_bp = lv_subject_get_int(bp_subj);
    lv_subject_set_int(bp_subj, to_int(UiBreakpoint::Medium));
    const auto entries = PanelWidgetConfig::build_default_grid();
    lv_subject_set_int(bp_subj, prev_bp);

    bool saw_printer_image = false;
    // No entry comes back half-placed: one code path would place it and another auto-place it.
    for (const auto& e : entries) {
        INFO("Widget '" << e.id << "' col=" << e.col << " row=" << e.row);
        if (e.has_grid_position()) {
            CHECK(e.col >= 0);
            CHECK(e.row >= 0);
            CHECK(e.colspan >= 1);
            CHECK(e.rowspan >= 1);
        } else {
            CHECK(e.col == -1);
            CHECK(e.row == -1);
        }
        if (e.id == "printer_image") {
            saw_printer_image = true;
            CHECK(e.has_grid_position());
            CHECK(e.col == 0);
            CHECK(e.row == 0);
        }
    }
    CHECK(saw_printer_image);
}

TEST_CASE("press_owns_widget: the press origin decides, with the grab band of drift",
          "[grid_edit][drag][resize][1169]") {
    GridEditMode em;
    const int band = GridEditModeTestAccess::edge_hit_band(em); // no container: fallback
    auto owns = [&](int x, int y, const lv_area_t& area) {
        return GridEditModeTestAccess::press_owns_widget(em, lv_point_t{x, y}, area);
    };

    // A press that lands slightly off a widget still owns it, up to the band.
    const lv_area_t box = {100, 50, 200, 150};
    CHECK(owns(150, 100, box));
    CHECK(owns(200, 100, box));
    CHECK(owns(200 + band, 100, box));
    CHECK_FALSE(owns(201 + band, 100, box));
    CHECK(owns(150, 50 - band, box));
    CHECK_FALSE(owns(150, 49 - band, box));
    CHECK(owns(100 - band, 100, box));
    CHECK_FALSE(owns(99 - band, 100, box));
    CHECK(owns(150, 150 + band, box));
    CHECK_FALSE(owns(150, 151 + band, box));

    // A resize that grows a widget drags away from it: by the drag threshold the
    // live pointer is past the band, but the origin on the edge still owns it and
    // still classifies as that edge.
    const lv_area_t sq = {100, 100, 300, 300};
    const lv_point_t origin{295, 200};
    const lv_point_t live{334, 200};
    REQUIRE(live.x > sq.x2 + band);
    CHECK(owns(origin.x, origin.y, sq));
    CHECK(em.detect_resize_edge(origin.x, origin.y, sq) == GridEditMode::ResizeEdge::Right);
    CHECK_FALSE(owns(live.x, live.y, sq));

    // The guard is anchored, not disabled: an origin nowhere near is turned away.
    CHECK_FALSE(owns(300 + band + 40, 200, sq));
}

TEST_CASE_METHOD(XMLTestFixture,
                 "dots overlay: the shield is kept and its lattice rebuilt for the selected "
                 "widget's snap step",
                 "[grid_edit][half_cell][dots]") {
    GridEditScene scene(test_screen(), "test_grid_edit_mode_dots");
    GridEditMode em;
    em.enter(scene.container, scene.config, GridEditScene::kPageIndex);
    lv_obj_t* dots_at_enter = GridEditModeTestAccess::shield(em);
    REQUIRE(dots_at_enter != nullptr);

    em.select_widget(scene.widget);
    // The same shield object: the indev glues a live gesture to its press target, so it is
    // never destroyed mid-session. What changes with the selection is the lattice it draws.
    CHECK(GridEditModeTestAccess::shield(em) == dots_at_enter);
    constexpr int cell = GridLayout::TRACKS_PER_CELL;
    REQUIRE(GridEditMode::dot_count(12, 8, 1, 1) != GridEditMode::dot_count(12, 8, cell, cell));
    CHECK(GridEditModeTestAccess::drawn_dot_count(em) == GridEditMode::dot_count(12, 8, 1, 1));
    em.exit();
}

// Undoing a trash removal from its toast

namespace {

/// GridEditScene's 'temperature', carrying a per-widget config, and with
/// @p with_fan a 'fan' beside it, so removing 'temperature' leaves its page in
/// place. The layout is saved as the session starts: what a restart reads.
struct UndoScene {
    GridEditScene scene;
    lv_obj_t* fan = nullptr;
    std::unique_ptr<GridEditMode> em = std::make_unique<GridEditMode>();

    UndoScene(lv_obj_t* parent, const std::string& id, bool with_fan) : scene(parent, id) {
        REQUIRE(lv_xml_register_component_from_file("A:ui_xml/tile_edit_callout.xml") ==
                LV_RESULT_OK);
        auto& entries = scene.config->page_entries_mut(GridEditScene::kPageIndex);
        entries[0].config = nlohmann::json{{"sensor", "extruder"}};
        if (with_fan) {
            fan = lv_obj_create(scene.container);
            lv_obj_set_name(fan, "fan");
            lv_obj_set_grid_cell(fan, LV_GRID_ALIGN_STRETCH, 6, GridEditScene::kColspan,
                                 LV_GRID_ALIGN_STRETCH, 0, GridEditScene::kRowspan);
            lv_obj_update_layout(scene.container);
            entries.push_back({"fan", true, nlohmann::json::object(), 6, 0, GridEditScene::kColspan,
                               GridEditScene::kRowspan});
        }
        em->set_rebuild_callback([]() {});
        REQUIRE(
            em->enter(scene.container, scene.config, static_cast<int>(GridEditScene::kPageIndex)));
        scene.config->save();
    }
    ~UndoScene() {
        em.reset();
        lv_obj_delete(scene.container);
    }

    /// A tap on the Remove row of @p widget's callout, past the rows' lockout.
    void trash(lv_obj_t* widget) {
        em->select_widget(widget);
        em->open_tile_callout();
        REQUIRE(em->is_callout_open());
        lv_obj_t* row =
            lv_obj_find_by_name(lv_obj_get_screen(scene.container), "tile_callout_remove");
        REQUIRE(row != nullptr);
        lv_tick_inc(helix::ui::TapLockout::kDefaultMs);
        lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
        CHECK_FALSE(em->is_callout_open());
    }
    nlohmann::json stored() const {
        auto* cfg = Config::get_instance();
        return cfg->get<nlohmann::json>(cfg->df() + "panel_widgets/" + scene.panel_id);
    }
    PanelWidgetEntry entry(const std::string& id) const {
        for (const auto& e : scene.config->page_entries(GridEditScene::kPageIndex)) {
            if (e.id == id) {
                return e;
            }
        }
        FAIL("no entry '" << id << "' on the page");
        return {};
    }
};

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "GridEditMode: Undo puts the removed widget back as it was",
                 "[grid_edit][undo]") {
    const bool with_fan = GENERATE(false, true);
    INFO((with_fan ? "a page the removal leaves populated" : "a page the removal empties"));
    UndoScene s(test_screen(), "test_undo_restores", with_fan);
    const nlohmann::json original = s.stored();

    s.trash(s.scene.widget);
    REQUIRE_FALSE(s.scene.config->is_placed("temperature"));
    // A removal that empties its page prunes it, and is saved on its own, so a
    // restart before Undo reads a whole layout.
    CHECK(s.scene.config->page_count() == (with_fan ? 2u : 1u));
    s.scene.config->flush_pending_save();
    CHECK(s.stored() != original);
    process_lvgl(50);

    REQUIRE(helix::ui::fire_last_toast_action());
    process_lvgl(50);
    // Same entry, config, page, cell, span and list position, saved again.
    CHECK(s.scene.config->save_pending());
    s.scene.config->flush_pending_save();
    CHECK(s.stored() == original);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "GridEditMode: Undo after the widget's spot was taken places it beside",
                 "[grid_edit][undo]") {
    UndoScene s(test_screen(), "test_undo_spot_taken", /*with_fan=*/true);
    const PanelWidgetEntry original = s.entry("temperature");
    s.trash(s.scene.widget);
    process_lvgl(50);
    REQUIRE(s.scene.config->place_entry("clock", GridEditScene::kPageIndex, original.col,
                                        original.row, original.colspan, original.rowspan) >= 0);

    REQUIRE(helix::ui::fire_last_toast_action());
    process_lvgl(50);

    const PanelWidgetEntry restored = s.entry("temperature");
    REQUIRE(restored.is_placed());
    CHECK(restored.config == original.config);
    CHECK(restored.colspan == original.colspan);
    CHECK(restored.rowspan == original.rowspan);
    for (const char* other : {"clock", "fan"}) {
        const PanelWidgetEntry e = s.entry(other);
        INFO(other);
        CHECK((restored.col >= e.col + e.colspan || e.col >= restored.col + restored.colspan ||
               restored.row >= e.row + e.rowspan || e.row >= restored.row + restored.rowspan));
    }
}

TEST_CASE_METHOD(XMLTestFixture, "GridEditMode: Undo after the session ends does nothing",
                 "[grid_edit][undo]") {
    UndoScene s(test_screen(), "test_undo_after_session", /*with_fan=*/true);
    s.trash(s.scene.widget);
    process_lvgl(50);
    SECTION("edit mode exited: the toast goes with it") {
        s.em->exit();
        CHECK(helix::ui::last_action_toast_dismissed());
    }
    SECTION("the session destroyed") {
        s.em.reset();
    }
    CHECK(helix::ui::fire_last_toast_action());
    process_lvgl(50);
    CHECK_FALSE(s.scene.config->is_placed("temperature"));
}

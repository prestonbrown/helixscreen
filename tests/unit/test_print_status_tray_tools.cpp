// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 356C LLC

#include "ui_ams_lane_spool.h"
#include "ui_ams_mini_status.h"
#include "ui_gcode_viewer.h"
#include "ui_panel_print_status.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/print_status_panel_test_access.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "print_status_tile_layout.h"
#include "target_tool.h"

#include <cstdlib>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// The filament lane tray on Print Status: the gate that decides whether a
// printer has one, and where each layout puts it.

TEST_CASE("side by side tiles never show the lane tray", "[print_status_tray]") {
    // Landscape 800x480, a landscape box with height to spare for a tray,
    // and a short portrait panel.
    for (const auto& [w, h] : {std::pair{760, 414}, {976, 520}, {288, 400}}) {
        const auto l = decide_print_status_tile_layout(w, h, 12, 48, 96, true);
        REQUIRE(l.arrangement == PrintStatusArrangement::SideBySide);
        CHECK(l.lane_tray == PrintStatusLaneTray::None);
        CHECK(l.lane_tray_h == 0);
    }
}

namespace {

/// The laid-out lane spools of a 4-lane tray in a `w` x `h` box.
std::vector<lv_obj_t*> tray_spools(lv_obj_t* screen, int32_t w, int32_t h, bool fill) {
    using helix::ui::AmsMiniFill;
    lv_obj_t* host = lv_obj_create(screen);
    lv_obj_set_size(host, w, h);
    lv_obj_set_style_pad_all(host, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(host, 0, LV_PART_MAIN);
    lv_obj_t* tray = ui_ams_mini_status_create(host, h);
    REQUIRE(tray != nullptr);
    lv_obj_set_size(tray, lv_pct(100), lv_pct(100));
    ui::UpdateQueue::instance().drain();
    lv_obj_update_layout(host);
    helix::ui::ams_mini_status_set_fill(tray, fill ? AmsMiniFill::On : AmsMiniFill::Off);
    ui_ams_mini_status_set_slot_count(tray, 4);
    for (int i = 0; i < 4; ++i) {
        ui_ams_mini_status_set_slot_label(tray, i, "PLA", 50);
    }
    ui_ams_mini_status_set_width(tray, w);
    ui::UpdateQueue::instance().drain();
    lv_obj_update_layout(host);
    ui_ams_mini_status_refresh(tray);
    lv_obj_update_layout(host);
    std::vector<lv_obj_t*> spools;
    for (int i = 0; i < 4; ++i) {
        lv_obj_t* cell = lv_obj_find_by_name(tray, ("spool_cell_" + std::to_string(i)).c_str());
        if (lv_obj_t* spool = cell ? lv_obj_find_by_name(cell, "lane_spool") : nullptr) {
            spools.push_back(spool);
        }
    }
    return spools;
}

std::set<int32_t> rows_of(const std::vector<lv_obj_t*>& spools) {
    std::set<int32_t> ys;
    for (lv_obj_t* s : spools) {
        lv_area_t a;
        lv_obj_get_coords(s, &a);
        ys.insert(a.y1);
    }
    return ys;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a fill tray sizes its spools from its height; the home tray keeps one row",
                 "[print_status_tray][ams_mini]") {
    ui_ams_mini_status_init();
    // The ultrawide column at 1920x480.
    const auto home = tray_spools(test_screen(), 360, 388, false);
    const auto fill = tray_spools(test_screen(), 360, 388, true);
    REQUIRE(home.size() == 4);
    REQUIRE(fill.size() == 4);

    // The home tray: one row, spools at its cap however tall the box.
    CHECK(rows_of(home).size() == 1);
    for (lv_obj_t* s : home) {
        CHECK(lv_obj_get_height(s) <= 56 + ui::kAmsLaneSpoolBadgeMarginPx);
    }
    // A fill tray wraps into two rows of larger spools.
    CHECK(rows_of(fill).size() == 2);
    CHECK(lv_obj_get_height(fill[0]) > lv_obj_get_height(home[0]) + 32);
    // Its lane badges stay at the home tray's size rather than covering the spool.
    lv_obj_t* home_badge = lv_obj_find_by_name(lv_obj_get_parent(home[0]), "spool_badge_0");
    lv_obj_t* fill_badge = lv_obj_find_by_name(lv_obj_get_parent(fill[0]), "spool_badge_0");
    REQUIRE((home_badge && fill_badge));
    CHECK(lv_obj_get_width(fill_badge) == lv_obj_get_width(home_badge));
}

// Which tools a print uses must not depend on how the viewer happens to be
// holding the file. Reading ParsedGCodeFile directly answered EMPTY for every
// STREAMED file, and a tool changer with 961MB of RAM (Snapmaker U1) streams
// every file above a few MB - so on that printer the answer was empty on every
// large print. Both consumers went silently dead with it: the print-scoped
// filament-runout badge, and the U1 reprint's SET_PRINT_USED_EXTRUDERS
// preamble.
//
// The files are real slicer output rather than synthesised fixtures. The
// multi-tool one is what test_detail_gcode_download_integrity.cpp already uses
// for this question: Orca, four filaments, standalone T0-T3 lines, so a correct
// answer is {0,1,2,3} and the bug's answer is {}.

namespace {

/// HELIX_GCODE_STREAMING is the documented override for
/// get_gcode_streaming_mode(), read fresh on every call. Saved and restored:
/// Catch2 runs the suite in one process and a leaked value would redirect every
/// later gcode load in this binary.
struct StreamingModeGuard {
    std::string prev_;
    bool had_prev_ = false;
    explicit StreamingModeGuard(const char* mode) {
        if (const char* old = ::getenv("HELIX_GCODE_STREAMING")) {
            prev_ = old;
            had_prev_ = true;
        }
        ::setenv("HELIX_GCODE_STREAMING", mode, 1);
    }
    ~StreamingModeGuard() {
        if (had_prev_) {
            ::setenv("HELIX_GCODE_STREAMING", prev_.c_str(), 1);
        } else {
            ::unsetenv("HELIX_GCODE_STREAMING");
        }
    }
};

/// Resolve a shipped gcode asset from the repo root or a build subdirectory,
/// the way MoonrakerAPIMock does.
std::string find_test_asset(const std::string& filename) {
    for (const auto& prefix : {"", "../", "../../"}) {
        std::string path = std::string(prefix) + "assets/test_gcodes/" + filename;
        if (std::filesystem::exists(path)) {
            return path;
        }
    }
    return {};
}

bool g_load_done = false;
bool g_load_ok = false;

void on_load_done(lv_obj_t*, void*, bool success) {
    g_load_done = true;
    g_load_ok = success;
}

class ToolsUsedFixture : public LVGLTestFixture {
  public:
    /// Load @p path into a fresh viewer under the given streaming mode and
    /// return the tool set it answers with.
    ///
    /// The viewer is given a real size because the streaming completion path
    /// reads the widget's coords to size its 2D renderer; a zero-sized widget
    /// would exercise a different branch than the panel does.
    std::set<int> tools_used_after_load(const std::string& path, const char* mode,
                                        lv_obj_t** out_viewer = nullptr) {
        StreamingModeGuard streaming(mode);

        lv_obj_t* viewer = helix::ui::gcode_viewer_create(lv_screen_active());
        REQUIRE(viewer != nullptr);
        lv_obj_set_size(viewer, 240, 240);
        lv_obj_update_layout(viewer);

        g_load_done = false;
        g_load_ok = false;
        helix::ui::gcode_viewer_set_load_callback(viewer, on_load_done, nullptr);
        helix::ui::gcode_viewer_load_file(viewer, path.c_str());

        // Both paths finish on a worker and report through the UpdateQueue, so
        // this needs real sleeps as well as virtual ticks - process_lvgl()
        // alone never yields to the parse thread.
        REQUIRE(wait_until([] { return g_load_done; }, /*timeout_ms=*/60000));
        REQUIRE(g_load_ok);

        std::set<int> tools = helix::ui::gcode_viewer_get_tools_used(viewer);
        if (out_viewer) {
            *out_viewer = viewer;
        } else {
            helix::ui::gcode_viewer_clear(viewer);
            lv_obj_delete(viewer);
            process_lvgl(50);
        }
        return tools;
    }
};

} // namespace

TEST_CASE_METHOD(ToolsUsedFixture, "A single-tool file still answers {0} when streamed",
                 "[gcode][viewer][tools_used][slow]") {
    // The single-extruder convention, which is the half the two paths do NOT
    // share by construction: GCodeParser::finalize() writes {0} for a file that
    // names no tool but carries a color palette, while the streaming index
    // scan has no opinion about palettes and reports nothing. Both answers have
    // to agree for the same file, so the convention is applied where they meet.
    // 3DBenchy carries no standalone T line at all and one filament color, so
    // the raw index scan reports nothing and the convention is the only thing
    // that can produce an answer.
    const std::string asset = find_test_asset("3DBenchy.gcode");
    REQUIRE_FALSE(asset.empty());

    const std::set<int> full_load = tools_used_after_load(asset, "off");
    const std::set<int> streamed = tools_used_after_load(asset, "on");
    CHECK(full_load == std::set<int>{0});
    CHECK(streamed == std::set<int>{0});
}

TEST_CASE_METHOD(ToolsUsedFixture, "PrintStatusPanel reads the tool set through the viewer",
                 "[gcode][viewer][tools_used][slow]") {
    // The panel is where the two consumers actually ask. Going back to
    // helix::ui::gcode_viewer_get_parsed_file() here re-empties both of them on exactly
    // the printers that stream, with the viewer-level answer still correct.
    const std::string asset = find_test_asset("u1_4color_ring.gcode");
    REQUIRE_FALSE(asset.empty());

    lv_obj_t* viewer = nullptr;
    const std::set<int> streamed = tools_used_after_load(asset, "on", &viewer);
    REQUIRE(viewer != nullptr);
    REQUIRE(streamed == std::set<int>{0, 1, 2, 3});

    {
        // Same construction as FanPanelFixture: the process-wide PrinterState,
        // subjects up for the panel's lifetime, torn down before the frame goes
        // away so the global XML registry stops naming this stack slot.
        PrintStatusPanel panel(get_printer_state(), nullptr);
        panel.init_subjects();

        // No viewer at all is the honest empty answer, and it must not be
        // confused with the streamed-file empty this test exists for.
        CHECK(PrintStatusPanelTestAccess::tools_used(panel).empty());

        PrintStatusPanelTestAccess::set_gcode_viewer(panel, viewer);
        CHECK(PrintStatusPanelTestAccess::tools_used(panel) == streamed);

        PrintStatusPanelTestAccess::set_gcode_viewer(panel, nullptr);
        panel.deinit_subjects();
    }

    helix::ui::gcode_viewer_clear(viewer);
    lv_obj_delete(viewer);
    process_lvgl(50);
}

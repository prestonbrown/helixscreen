// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_select.h"
#include "ui_print_select_detail_view.h"

#include "../test_helpers/print_select_panel_fixture.h"
#include "../test_helpers/print_select_panel_test_access.h"
#include "lvgl.h"
#include "print_detail_layout.h"
#include "print_status_tile_layout.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::ui::decide_detail_portrait_preview;
using namespace helix;

namespace {
// 480x800 portrait numbers: preview 452 wide -> base 226 (2:1), floor 150.
constexpr int W = 452;
constexpr int kBase = W / 2;
constexpr int kFloor = W / 3;
constexpr int kTile = 48;
constexpr int kGap = 6;
constexpr int kGridTop = 120; // tile grid starts 120px into the scroll content
constexpr int kPitch = kTile + kGap;
// The shrink target: the middle of the second tile row.
constexpr int kTarget = kGridTop + kPitch + kTile / 2;

} // namespace

TEST_CASE("portrait preview height for a column of a preview and tile rows",
          "[print_detail_layout]") {
    constexpr int kFits = kBase + 200;
    constexpr int kShort = 378; // base leaves 152px, too little for the content below
    // nudged rows: the edge falls in a grid gap or a tile's outer quarter and moves mid-tile
    constexpr int kInGap = kBase + kGridTop + 2 * kPitch - 3;
    constexpr int kRowTop = kBase + kGridTop + 2 * kPitch + 8;
    constexpr int kRowBottom = kBase + kGridTop + kPitch + kTile - 2;
    constexpr int kNudge = -1; // any height under base that leaves the edge mid-tile
    struct Row {
        const char* name;
        int avail, content, tile;
        bool fit_all;
        int expected;
    };
    const Row rows[] = {
        {"content fits", kFits, 150, kTile, false, kBase},
        {"no tile rows", 400, 1000, 0, false, kBase},
        {"overflow cuts row 2 through its middle", kShort, 300, kTile, false, kShort - kTarget},
        {"content ends before row 2's middle", kShort, 170, kTile, false, kShort - 170},
        {"shrink stops at the width / 3 floor", 298, 300, kTile, false, kFloor},
        {"edge already mid-tile", kBase + kTarget, 1000, kTile, false, kBase},
        {"edge in a grid gap", kInGap, 1000, kTile, false, kNudge},
        {"edge in a tile's top outer quarter", kRowTop, 1000, kTile, false, kNudge},
        {"edge in a tile's bottom outer quarter", kRowBottom, 1000, kTile, false, kNudge},
        {"fit_all shows the whole content", kShort, 220, kTile, true, kShort - 220},
        {"the same column without fit_all", kShort, 220, kTile, false, kShort - kTarget},
        {"fit_all below the floor cuts row 2", kShort, 300, kTile, true, kShort - kTarget},
        {"fit_all on a column that fits at base", kFits, 150, kTile, true, kBase},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const int h = decide_detail_portrait_preview(W, row.avail, row.content, kGridTop, row.tile,
                                                     kGap, row.fit_all);
        if (row.expected != kNudge) {
            CHECK(h == row.expected);
            continue;
        }
        CHECK(h < kBase);
        CHECK(kBase - h <= kGap + kTile / 2);
        const int in_row = (row.avail - h - kGridTop) % kPitch;
        CHECK(in_row >= kTile / 4);
        CHECK(in_row <= kTile - kTile / 4);
    }
}

// The print file detail view's metadata strip, driven through the real
// PrintSelectPanel: the panel owns the selected file's subjects the strip binds.

namespace {

/// Holds the strip in its full landscape form (above micro) for the test's span.
class FullStrip {
  public:
    FullStrip()
        : bp_(lv_xml_get_subject(nullptr, "ui_breakpoint")),
          portrait_(lv_xml_get_subject(nullptr, "ui_is_portrait")) {
        REQUIRE(bp_ != nullptr);
        REQUIRE(portrait_ != nullptr);
        real_bp_ = lv_subject_get_int(bp_);
        real_portrait_ = lv_subject_get_int(portrait_);
        lv_subject_set_int(bp_, 3);
        lv_subject_set_int(portrait_, 0);
    }
    ~FullStrip() {
        lv_subject_set_int(bp_, real_bp_);
        lv_subject_set_int(portrait_, real_portrait_);
    }

  private:
    lv_subject_t* bp_;
    lv_subject_t* portrait_;
    int32_t real_bp_ = 0;
    int32_t real_portrait_ = 0;
};

lv_obj_t* detail_root(PrintSelectPanel& panel) {
    helix::ui::PrintSelectDetailView* view = PrintSelectPanelTestAccess::detail_view(panel);
    REQUIRE(view != nullptr);
    lv_obj_t* const root = view->get_widget();
    REQUIRE(root != nullptr);
    return root;
}

bool inside(lv_obj_t* outer, lv_obj_t* inner) {
    lv_area_t o;
    lv_area_t i;
    lv_obj_get_coords(outer, &o);
    lv_obj_get_coords(inner, &i);
    return i.x1 >= o.x1 && i.x2 <= o.x2 && i.y1 >= o.y1 && i.y2 <= o.y2;
}

} // namespace

TEST_CASE_METHOD(PrintSelectPanelFixture,
                 "The material stat shows a named material only where the Filaments card does not",
                 "[print_select][detail][metadata_strip]") {
    FullStrip full;
    panel_->set_selected_file("cube.gcode", "", "1h", "10 g", 50, "10 mm", 0.2, "PLA");
    drain();
    lv_obj_t* const material = lv_obj_find_by_name(detail_root(*panel_), "detail_stat_material");
    REQUIRE(material != nullptr);
    lv_subject_t* const card = lv_xml_get_subject(nullptr, "filament_mapping_visible");
    REQUIRE(card != nullptr);

    lv_subject_set_int(card, 0);
    CHECK_FALSE(lv_obj_is_hidden(material));
    lv_subject_set_int(card, 1);
    CHECK(lv_obj_is_hidden(material));

    // A file that names no material (a USB file, no metadata) shows no bare icon.
    lv_subject_set_int(card, 0);
    panel_->set_selected_file("usb.gcode", "", "--", "--", 0, "--", 0.0, "");
    drain();
    CHECK(lv_obj_is_hidden(material));
    panel_->set_selected_file("cube.gcode", "", "1h", "10 g", 50, "10 mm", 0.2, "PETG");
    drain();
    CHECK_FALSE(lv_obj_is_hidden(material));
}

// Ultrawide columns: preview square, info, printer, readouts, buttons.

namespace {
/// Preview, printer, info and actions, plus the Tune and readouts columns when
/// shown, each with one gap.
int32_t columns_total(const PrintStatusColumns& c, int32_t gap) {
    const int32_t columns = c.preview_w + c.info_w + c.printer_w + c.readouts_w + c.actions_w;
    const int32_t gaps = 3 + (c.tune_w > 0 ? 1 : 0) + (c.readouts_w > 0 ? 1 : 0);
    return columns + c.tune_w + gaps * gap;
}
} // namespace

// The columns in order of giving way: the readouts go before the Tune column, which shows only
// while the info column keeps its floor (70% of the height); a lane tray never meets readouts.
TEST_CASE("ultrawide columns: widths by content size, Tune and lane tray",
          "[print_status_tile_layout][ultrawide][tune_inline]") {
    struct Row {
        int w, h, gap;
        bool tune, tray;
        int tune_w, readouts_w, printer_w, preview_w, actions_w, info_w;
    };
    const Row rows[] = {
        {1410, 269, 6, true, false, 295, 0, 376, 269, 102, 344},  // 1480x320
        {1820, 372, 8, true, false, 300, 0, 520, 372, 141, 455},  // 1920x440: Tune capped
        {1410, 269, 6, false, false, 0, 250, 376, 269, 102, 389}, // no running print
        {1700, 372, 8, false, false, 0, 337, 372, 372, -1, 446},  // printer at its floor
        {1100, 340, 8, false, true, 0, 0, 340, 204, 129, 403},    // preview at its 60% floor
    };
    for (const auto& row : rows) {
        CAPTURE(row.w, row.h, row.tune, row.tray);
        const auto c = decide_print_status_columns(row.w, row.h, row.gap, row.tune, row.tray);
        CHECK(c.tune_w == row.tune_w);
        CHECK(c.readouts_w == row.readouts_w);
        CHECK(c.printer_w == row.printer_w);
        CHECK(c.preview_w == row.preview_w);
        if (row.actions_w >= 0) {
            CHECK(c.actions_w == row.actions_w);
        }
        CHECK(c.info_w == row.info_w);
        CHECK(columns_total(c, row.gap) == row.w);
    }

    // Readouts and Tune stay together down to 1448 px; one less and the readouts go.
    const auto with_both = decide_print_status_columns(1448, 269, 6, true);
    CHECK(with_both.tune_w == 295);
    CHECK(with_both.readouts_w == 188);
    CHECK(with_both.info_w == 269);
    const auto tune_only = decide_print_status_columns(1447, 269, 6, true);
    CHECK(tune_only.tune_w == 295);
    CHECK(tune_only.readouts_w == 0);
    CHECK(tune_only.info_w > 269);
    CHECK(columns_total(tune_only, 6) == 1447);

    // Without readouts, Tune stays down to 1173 px; below that the Tune button comes back.
    const auto fits = decide_print_status_columns(1173, 269, 6, true);
    CHECK(fits.tune_w == 295);
    CHECK(fits.readouts_w == 0);
    CHECK(fits.info_w == 188);
    const auto short_by_one = decide_print_status_columns(1172, 269, 6, true);
    CHECK(short_by_one.tune_w == 0);
    CHECK(short_by_one.info_w > 188);
    CHECK(columns_total(short_by_one, 6) == 1172);

    // Readouts alone show only while the info column is as wide as the height.
    const auto with = decide_print_status_columns(1300, 340, 8);
    CHECK(with.readouts_w == 255);
    CHECK(with.info_w == 340);
    CHECK(columns_total(with, 8) == 1300);
    const auto without = decide_print_status_columns(1299, 340, 8);
    CHECK(without.readouts_w == 0);
    CHECK(without.info_w > 340);
    CHECK(columns_total(without, 8) == 1299);

    const auto tray = decide_print_status_columns(1880, 400, 12, false, true);
    CHECK(tray.readouts_w == 0);
    CHECK(tray.info_w >= 400);
    CHECK(columns_total(tray, 12) == 1880);

    // From the Medium tier up the type is larger, and Tune rows clip below 95% of the height.
    CHECK(decide_print_status_columns(1850, 402, 12, true, true).tune_w == 381);
    CHECK(decide_print_status_columns(1850, 372, 12, true, true).tune_w == 300);
    CHECK(decide_print_status_columns(3200, 624, 12, true, true).tune_w == 592);
}

TEST_CASE("ultrawide tile layout sizes the job tile as the preview square",
          "[print_status_tile_layout][ultrawide]") {
    const auto l = decide_print_status_ultrawide_layout(1410, 269, 6, false, true);
    CHECK(l.arrangement == PrintStatusArrangement::SideBySide);
    CHECK(l.job_w == 269);
    CHECK(l.job_h == 269);
    CHECK(l.printer_w == 376);
    CHECK(l.printer_h == 269);
    CHECK(l.columns.info_w == 344);
    CHECK_FALSE(l.checklist_compact);
    CHECK(decide_print_status_ultrawide_layout(900, 160, 6).checklist_compact);
}

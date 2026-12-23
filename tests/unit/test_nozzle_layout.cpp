// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_fixtures.h"
#include "nozzle_renderer_a4t.h"
#include "nozzle_renderer_bambu.h"
#include "nozzle_renderer_creality_k1.h"
#include "nozzle_renderer_creality_k2.h"
#include "nozzle_renderer_jabberwocky.h"
#include "nozzle_renderer_stealthburner.h"
#include "src/ui/panel_widgets/nozzle_layout.h"

#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::decide_nozzle_layout;
using helix::NozzleLabelMode;
using helix::NozzleLayoutDecision;
using helix::NozzleRowWidths;
using helix::NozzleStackHeights;

// decide_nozzle_layout(): the tile's height picks the font tier, its width the
//        column count and the label rung (spelling, then bare number, then icon alone).
//
// The row widths are measured on an 800x480 panel: BASE is idle ("23.5° off" values),
// HEATED printing ("/ 220°"), WIDE is de/ru, where the position label is the wider spelling.

namespace {

/// Whole-row widths for one font: the row spelled with the nozzle name, with
/// the position label, with the bare number, and with no label at all.
constexpr NozzleRowWidths widths(int long_px, int short_px, int number_px, int icon_px) {
    return {long_px, short_px, number_px, icon_px};
}

constexpr NozzleRowWidths kBaseNormal = widths(157, 138, 75, 60);
constexpr NozzleRowWidths kBaseCompact = widths(133, 118, 62, 48);
constexpr NozzleRowWidths kHeatedNormal = widths(187, 168, 68, 53);
constexpr NozzleRowWidths kHeatedCompact = widths(155, 140, 57, 43);
// de/ru: the position label is the wider spelling, so the long form wins at
// every width and the fallbacks have to work without swapping spellings.
constexpr NozzleRowWidths kWideNormal = widths(157, 207, 75, 60);
constexpr NozzleRowWidths kWideCompact = widths(127, 167, 62, 48);

/// Per-line stack heights as measured: base 15 (title + padding + rounding),
/// one row line + inter-row pad at each font. Five stacked items (4 extruders
/// + bed) come to 150px normal / 130px compact, the live numbers.
constexpr NozzleStackHeights kTall{15, 27, 23};

/// The unknown-height (pre-layout) contract: no vertical constraint.
constexpr int kAnyH = 0;

} // namespace

TEST_CASE("Height picks the font, width the columns and the label", "[nozzle][layout][1613]") {
    using Label = NozzleLabelMode;
    constexpr bool kNormal = false, kCompact = true;
    struct Widths {
        NozzleRowWidths normal, compact;
    };
    const Widths base{kBaseNormal, kBaseCompact};
    const Widths heated{kHeatedNormal, kHeatedCompact};
    const Widths wide{kWideNormal, kWideCompact};
    const Widths equal{widths(157, 157, 88, 73), widths(133, 133, 82, 69)};
    struct Row {
        const char* name;
        Widths w;
        int width, height, rows, columns;
        Label label;
        bool font;
    };
    // The gap is 12, so two columns need 2 * 138 + 12 = 288 for BASE.
    const Row table[] = {
        {"one column, long", base, 196, kAnyH, 4, 1, Label::Long, kNormal},
        {"split boundary", base, 288, kAnyH, 4, 2, Label::Short, kNormal},
        {"one under the split", base, 287, kAnyH, 4, 1, Label::Long, kNormal},
        {"one extruder never splits", base, 500, kAnyH, 1, 1, Label::Long, kNormal},
        {"zero rows", base, 500, kAnyH, 0, 1, Label::Long, kNormal},
        {"zero width", base, 0, kAnyH, 4, 1, Label::Long, kNormal},
        {"negative width", base, -50, kAnyH, 4, 1, Label::Long, kNormal},
        {"one under the long spelling", base, 156, kAnyH, 4, 1, Label::Short, kNormal},
        {"equal forms, neither fits", equal, 160, kAnyH, 4, 1, Label::Long, kNormal},
        {"normal number over compact spelling", wide, 130, kAnyH, 4, 1, Label::Number, kNormal},
        {"de two columns", wide, 400, kAnyH, 4, 2, Label::Long, kNormal},
        {"short tile", base, 200, 120, 4, 1, Label::Long, kCompact},
        {"height boundary", base, 200, 150, 4, 1, Label::Long, kNormal},
        {"one under the height", base, 200, 149, 4, 1, Label::Long, kCompact},
        {"104 wide, shorter than both stacks", base, 104, 102, 4, 1, Label::Number, kCompact},
        {"104 wide, grown taller", base, 104, 161, 4, 1, Label::Number, kNormal},
        {"number, no spelling fits", base, 120, kAnyH, 4, 1, Label::Number, kNormal},
        {"compact icon is the floor", base, 59, kAnyH, 4, 1, Label::None, kCompact},
        {"below the compact icon", base, 42, kAnyH, 4, 1, Label::None, kCompact},
        {"the reported ru tile", heated, 104, 215, 4, 1, Label::Number, kNormal},
        {"163 idle", base, 163, 215, 4, 1, Label::Long, kNormal},
        {"163 heated", heated, 163, 215, 4, 1, Label::Number, kNormal},
        {"two columns wrap the stack", base, 288, 110, 4, 2, Label::Short, kNormal},
    };
    for (const Row& row : table) {
        INFO(row.name);
        const NozzleLayoutDecision d = decide_nozzle_layout(row.width, row.height, 12, row.w.normal,
                                                            row.w.compact, row.rows, kTall);
        CHECK(d.columns == row.columns);
        CHECK(d.label_mode == row.label);
        CHECK(d.use_compact_font == row.font);
    }
}

namespace {

using DrawFn = void (*)(lv_layer_t*, int32_t, int32_t, std::optional<lv_color_t>, int32_t,
                        lv_opa_t);

constexpr int32_t kSize = 200;

std::vector<uint8_t> render(lv_obj_t* canvas, DrawFn draw, std::optional<lv_color_t> filament) {
    lv_canvas_fill_bg(canvas, lv_color_hex(0x1A1A1A), LV_OPA_COVER);
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    draw(&layer, kSize / 2, kSize / 2, filament, 16, LV_OPA_COVER);
    lv_canvas_finish_layer(canvas, &layer);
    const lv_draw_buf_t* buf = lv_canvas_get_draw_buf(canvas);
    return std::vector<uint8_t>(buf->data, buf->data + buf->header.stride * kSize);
}

} // namespace

// Black and mid-grey are real filament colors: a loaded tip must not fall
// back to the unloaded metal just because of the color it carries.
TEST_CASE_METHOD(XMLTestFixture, "Nozzle tip shows loaded black and grey filament",
                 "[nozzle_renderer]") {
    lv_obj_t* canvas = lv_canvas_create(test_screen());
    lv_draw_buf_t* draw_buf =
        lv_draw_buf_create(kSize, kSize, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    REQUIRE(draw_buf != nullptr);
    lv_canvas_set_draw_buf(canvas, draw_buf);

    const struct {
        const char* name;
        DrawFn draw;
    } renderers[] = {
        {"a4t", draw_nozzle_a4t},
        {"bambu", draw_nozzle_bambu},
        {"creality_k1", draw_nozzle_creality_k1},
        {"creality_k2", draw_nozzle_creality_k2},
        {"jabberwocky", draw_nozzle_jabberwocky},
        {"stealthburner", draw_nozzle_stealthburner},
    };

    for (const auto& r : renderers) {
        const auto unloaded = render(canvas, r.draw, std::nullopt);
        for (uint32_t hex : {0x000000u, 0x808080u, 0x3A3A3Au}) {
            INFO(r.name << " filament 0x" << std::hex << hex);
            const bool differs = render(canvas, r.draw, lv_color_hex(hex)) != unloaded;
            CHECK(differs);
        }
    }

    lv_obj_delete(canvas);
    lv_draw_buf_destroy(draw_buf);
}

// SPDX-License-Identifier: GPL-3.0-or-later
#include "callout_layout.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

// a picture taller than wide
constexpr int kCorexyW = 829, kCorexyH = 871;     // a squarer one
constexpr int kChipH = 22, kRowGap = 6, kGap = 4; // the print status tile's chips at micro

CalloutChipIn heater(CalloutKind k) {
    CalloutChipIn c{k, 100, NormPoint{0.5f, 0.5f}};
    c.w_row = 72;       // icon, reading, status glyph
    c.w_row_plain = 52; // icon and reading
    return c;
}

CalloutChipIn fan(CalloutKind k, bool expendable) {
    CalloutChipIn c{k, 80, NormPoint{0.6f, 0.4f}, expendable, 59};
    return c;
}

/// The print status printer tile in portrait, as measured at 272x480 (row 256)
/// and 320x480 (row 304), with the row offered and hidden.
CalloutLayoutInput portrait(int area_w, int area_h, int img_w, int img_h, int row_w) {
    CalloutLayoutInput in;
    in.area_w = area_w;
    in.area_h = area_h;
    in.image_w = img_w;
    in.image_h = img_h;
    in.tagged = true;
    in.chip_h = kChipH;
    in.compact_chip_h = 21;
    in.gap = kGap;
    in.min_line = 8;
    in.row = {row_w, kRowGap, false};
    in.budget = {heater(CalloutKind::Nozzle), heater(CalloutKind::Bed),
                 heater(CalloutKind::Chamber), fan(CalloutKind::Fan, false)};
    in.active = in.budget;
    return in;
}

bool overlaps(const CalloutRect& a, const CalloutRect& b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

void check_in_row(const CalloutLayout& l, int row_w) {
    CHECK(l.row_h == kChipH);
    for (size_t i = 0; i < l.chips.size(); ++i) {
        const CalloutRect& r = l.chips[i].rect;
        CHECK((r.x >= 0 && r.y >= 0 && r.x + r.w <= row_w && r.y + r.h <= l.row_h));
        CHECK_FALSE(l.chips[i].has_line);
        for (size_t j = i + 1; j < l.chips.size(); ++j)
            CHECK_FALSE(overlaps(r, l.chips[j].rect));
    }
}

} // namespace

TEST_CASE("row below: the row keeps the heaters' status glyphs where they fit",
          "[callout_layout][print_status]") {
    const auto l = compute_callout_layout(portrait(139, 202, kCorexyW, kCorexyH, 304));
    REQUIRE(l.mode == CalloutMode::RowBelow);
    CHECK_FALSE(l.row_plain);
    CHECK(l.chips.size() == 4);
    check_in_row(l, 304);
    // Heaters first, in reading order, the fan last.
    CHECK(l.chips.front().kind == CalloutKind::Nozzle);
    CHECK(l.chips.back().kind == CalloutKind::Fan);
}

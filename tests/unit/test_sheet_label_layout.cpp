// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "label_bitmap.h"
#include "sheet_label_layout.h"

#include "../catch_amalgamated.hpp"

using helix::LabelBitmap;
using namespace helix::label;

namespace {

int to_px(float mm) {
    return static_cast<int>(mm * 300 / 25.4f);
}

/// Whether the pixel at the center of a cell on a 300 DPI page is black.
bool cell_filled(const LabelBitmap& page, const SheetTemplate& t, int col, int row) {
    const int w = to_px(t.label_width_mm);
    const int h = to_px(t.label_height_mm);
    return page.get_pixel(to_px(t.margin_left_mm) + col * (w + to_px(t.gap_x_mm)) + w / 2,
                          to_px(t.margin_top_mm) + row * (h + to_px(t.gap_y_mm)) + h / 2);
}

} // namespace

TEST_CASE("Sheet paper sizes and their templates", "[label][sheet]") {
    struct Row {
        PaperSize paper;
        int width_px;
        int height_px;
        float width_mm;
        float height_mm;
        const char* pwg;
    };
    const Row rows[] = {
        {PaperSize::LETTER, 2550, 3300, 215.9f, 279.4f, "na_letter_8.5x11in"},
        {PaperSize::A4, 2480, 3508, 210.0f, 297.0f, "iso_a4_210x297mm"},
    };
    for (const Row& r : rows) {
        INFO(r.pwg);
        const auto dims = get_page_dimensions(r.paper, 300);
        CHECK(dims.width_px == Catch::Approx(r.width_px).margin(2));
        CHECK(dims.height_px == Catch::Approx(r.height_px).margin(2));
        CHECK(dims.width_mm == Catch::Approx(r.width_mm).margin(0.1f));
        CHECK(dims.height_mm == Catch::Approx(r.height_mm).margin(0.1f));
        CHECK(std::string(get_pwg_media_keyword(r.paper)) == r.pwg);

        const auto templates = get_templates_for_paper(r.paper);
        REQUIRE_FALSE(templates.empty());
        for (const auto* t : templates) {
            CHECK(t->paper == r.paper);
        }
    }

    // Avery 5160, 66.7 x 25.4 mm
    const auto label = sheet_template_to_label_size(get_sheet_templates()[0], 300);
    CHECK(label.width_px == Catch::Approx(787).margin(2));
    CHECK(label.height_px == 300);
    CHECK(label.dpi == 300);
}

TEST_CASE("tile_labels_on_page fills the asked number of cells", "[label][sheet]") {
    LabelBitmap label(10, 10);
    label.fill(true);
    const auto& tmpl = get_sheet_templates()[0]; // Avery 5160, Letter: 3 x 10

    for (const auto& [count, filled] : {std::pair{0, 30}, std::pair{1, 1}, std::pair{5, 5}}) {
        CAPTURE(count);
        const auto page = tile_labels_on_page(label, tmpl, count, 0, 300);
        CHECK(page.width() == 2550);
        CHECK(page.height() == 3300);
        // Cells fill in reading order.
        for (int i = 0; i < tmpl.columns * tmpl.rows; ++i) {
            CAPTURE(i);
            CHECK(cell_filled(page, tmpl, i % tmpl.columns, i / tmpl.columns) == (i < filled));
        }
    }
}

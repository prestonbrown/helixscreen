// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "label_bitmap.h"
#include "pwg_raster.h"
#include "sheet_label_layout.h"

#include "../catch_amalgamated.hpp"

using helix::LabelBitmap;
using namespace helix::pwg;
using namespace helix::label;

// Helper to read big-endian uint32 from a buffer
static uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

// PackBits encoding

// Decodes one PWG Raster scanline (PWG 5102.4 / CUPS raster compression, 1-byte pixels):
// 0..127 repeats the next pixel count+1 times, 129..255 copies 257-count literal pixels.
// 128 is not a valid PWG code; it fails the decode.
static bool pwg_decode_line(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    size_t i = 0;
    while (i < in.size()) {
        uint8_t code = in[i++];
        if (code == 128)
            return false;
        if (code < 128) {
            if (i >= in.size())
                return false;
            out.insert(out.end(), static_cast<size_t>(code) + 1, in[i++]);
        } else {
            size_t n = 257 - static_cast<size_t>(code);
            if (i + n > in.size())
                return false;
            out.insert(out.end(), in.begin() + i, in.begin() + i + n);
            i += n;
        }
    }
    return true;
}

TEST_CASE("PackBits encodes literals and runs, and decodes back", "[label][pwg]") {
    struct Row {
        const char* name;
        std::vector<uint8_t> in;
        std::vector<uint8_t> encoded; ///< literals: 257 - count; runs: count - 1
    };
    const Row rows[] = {
        {"literals", {1, 2, 3, 4}, {253, 1, 2, 3, 4}},
        // 257 - 1 does not fit a byte; one pixel is a run of length 1.
        {"single literal", {0x42}, {0, 0x42}},
        {"run", std::vector<uint8_t>(10, 0xAA), {9, 0xAA}},
        {"longest run", std::vector<uint8_t>(128, 0x55), {127, 0x55}},
        {"literals then run", {1, 2, 3, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}, {254, 1, 2, 3, 4, 0xFF}},
        {"empty", {}, {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        std::vector<uint8_t> out;
        packbits_encode(row.in.data(), row.in.size(), out);
        CHECK(out == row.encoded);
    }

    std::vector<uint8_t> input;
    for (int i = 0; i < 300; i++)
        input.push_back(static_cast<uint8_t>(i * 7)); // 300 distinct-neighbor bytes
    input.insert(input.end(), 200, 0xFF);             // a run longer than 128
    input.insert(input.end(), {0x00, 0x10, 0x20, 0x20, 0x30});
    std::vector<uint8_t> encoded;
    packbits_encode(input.data(), input.size(), encoded);
    std::vector<uint8_t> decoded;
    REQUIRE(pwg_decode_line(encoded, decoded));
    REQUIRE(decoded == input);
}

// Page header

// Offsets are PWG 5102.4 section 4.3 (the CUPS cups_page_header2_t layout).
TEST_CASE("Page header - every field at its PWG 5102.4 offset", "[label][pwg]") {
    PageParams params;
    params.hw_resolution_x = 300;
    params.hw_resolution_y = 300;
    params.width_px = 2480; // A4 at 300 dpi
    params.height_px = 3508;
    params.color_space = ColorSpace::SGRAY;
    params.bits_per_color = 8;
    params.bits_per_pixel = 8;
    params.num_colors = 1;
    params.page_size_name = "iso_a4_210x297mm";

    auto hdr = build_page_header(params);
    REQUIRE(hdr.size() == 1796);
    const uint8_t* h = hdr.data();

    REQUIRE(std::string(reinterpret_cast<const char*>(h + 0)) == "PwgRaster");    // MediaClass
    REQUIRE(std::string(reinterpret_cast<const char*>(h + 128)) == "stationery"); // MediaType
    REQUIRE(read_be32(h + 276) == 300);                                           // HWResolution
    REQUIRE(read_be32(h + 280) == 300);
    REQUIRE(read_be32(h + 340) == 1);    // NumCopies
    REQUIRE(read_be32(h + 352) == 595);  // PageSize[0], points
    REQUIRE(read_be32(h + 356) == 842);  // PageSize[1], points
    REQUIRE(read_be32(h + 368) == 0);    // Tumble
    REQUIRE(read_be32(h + 372) == 2480); // Width
    REQUIRE(read_be32(h + 376) == 3508); // Height
    REQUIRE(read_be32(h + 380) == 0);    // cupsMediaType
    REQUIRE(read_be32(h + 384) == 8);    // BitsPerColor
    REQUIRE(read_be32(h + 388) == 8);    // BitsPerPixel
    REQUIRE(read_be32(h + 392) == 2480); // BytesPerLine
    REQUIRE(read_be32(h + 396) == 0);    // ColorOrder: chunky
    REQUIRE(read_be32(h + 400) == static_cast<uint32_t>(ColorSpace::SGRAY));
    REQUIRE(read_be32(h + 404) == 0); // cupsCompression
    REQUIRE(read_be32(h + 420) == 1); // NumColors
    REQUIRE(read_be32(h + 452) == 1); // TotalPageCount
    REQUIRE(read_be32(h + 456) == 1); // CrossFeedTransform
    REQUIRE(read_be32(h + 460) == 1); // FeedTransform
    REQUIRE(std::string(reinterpret_cast<const char*>(h + 1732)) == "iso_a4_210x297mm");
}

// Full generation

TEST_CASE("Generate writes the sync word, the header and repeat-counted PackBits lines",
          "[label][pwg]") {
    LabelBitmap bmp(16, 6);
    bmp.fill(false);
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 16; x++)
            bmp.set_pixel(x, y, true);
    for (int x = 0; x < 16; x += 2)
        bmp.set_pixel(x, 4, true);

    PageParams params;
    params.width_px = 16;
    params.height_px = 6;
    auto out = generate(bmp, params);

    REQUIRE(out.size() > 4 + 1796);
    CHECK(std::string(out.begin(), out.begin() + 4) == "RaS2");
    CHECK(read_be32(out.data() + 4 + 372) == 16);
    CHECK(read_be32(out.data() + 4 + 376) == 6);

    // Each line: extra repeats, then the PackBits line. 1bpp black is 8bpp 0x00.
    const std::vector<uint8_t> data(out.begin() + 4 + 1796, out.end());
    const std::vector<uint8_t> expected = {3,    15,   0x00, // 4 black
                                           0,    241,  0x00, 0xFF, 0x00, 0xFF, 0x00,
                                           0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, // 1 striped
                                           0xFF, 0x00, 0xFF, 0x00, 0xFF,       //
                                           0,    15,   0xFF};                  // 1 white
    CHECK(data == expected);
}

// Multi-page generation

TEST_CASE("Generate multi: no pages, one page, and TotalPageCount", "[label][pwg]") {
    LabelBitmap a(8, 2);
    LabelBitmap b(8, 2);
    a.fill(false);
    b.fill(false);
    PageParams params;
    params.width_px = 8;
    params.height_px = 2;

    // No pages: no output, not even the sync word.
    CHECK(generate_multi({}, params).empty());
    CHECK(generate_multi({&a}, params) == generate(a, params));

    auto out = generate_multi({&a, nullptr, &b}, params);
    CHECK(read_be32(out.data() + 4 + 452) == 2);
}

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

// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ipp_protocol.h"
#include "label_bitmap.h"
#include "label_printer_utils.h"
#include "label_renderer.h"
#include "spoolman_types.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

static helix::LabelSize continuous_62mm() {
    return {"62mm", 696, 0, 300, 0x0A, 62, 0};
}

static helix::LabelSize continuous_29mm() {
    return {"29mm", 306, 0, 300, 0x0A, 29, 0};
}

static helix::LabelSize diecut_62x29() {
    return {"62x29mm", 696, 271, 300, 0x0B, 62, 29};
}

/// Check if bitmap has any black pixels
static bool has_black_pixels(const helix::LabelBitmap& bmp) {
    for (int y = 0; y < bmp.height(); y++)
        for (int x = 0; x < bmp.width(); x++)
            if (bmp.get_pixel(x, y))
                return true;
    return false;
}

// Untracked spools (spoolman_id == 0): no Spoolman record, so the QR code and
// the "#n" ID text must be omitted rather than rendering "web+spoolman:s-0"
// and "#0". Negative IDs stay reserved for preview/test labels and keep a QR.

/// A spool with no Spoolman record — the AMS slot editor's untracked case.
static SpoolInfo make_untracked_spool() {
    SpoolInfo spool;
    spool.id = 0; // untracked
    spool.vendor = "Hatchbox";
    spool.material = "PLA";
    spool.filament_name = "Red";
    spool.remaining_weight_g = 800;
    return spool;
}

/// Same fields, but with a real Spoolman ID.
static SpoolInfo make_tracked_spool() {
    SpoolInfo spool = make_untracked_spool();
    spool.id = 42;
    return spool;
}

/// Maximal runs of consecutive rows that contain at least one black pixel.
/// A QR code is a single tall contiguous run; text renders as one run per line.
static std::vector<std::pair<int, int>> row_bands(const helix::LabelBitmap& bmp) {
    std::vector<std::pair<int, int>> bands;
    bool in_band = false;
    int start = 0;
    for (int y = 0; y < bmp.height(); y++) {
        bool black = false;
        for (int x = 0; x < bmp.width() && !black; x++)
            black = bmp.get_pixel(x, y);
        if (black && !in_band) {
            in_band = true;
            start = y;
        } else if (!black && in_band) {
            in_band = false;
            bands.emplace_back(start, y - 1);
        }
    }
    if (in_band)
        bands.emplace_back(start, bmp.height() - 1);
    return bands;
}

// TEST_MIRROR_OK: count_black_pixels() measures a LabelBitmap; niimbot_protocol.cpp's counts raw
// packed bytes
static int count_black_pixels(const helix::LabelBitmap& bmp) {
    int count = 0;
    for (int y = 0; y < bmp.height(); y++)
        for (int x = 0; x < bmp.width(); x++)
            if (bmp.get_pixel(x, y))
                count++;
    return count;
}

/// Height of the tallest contiguous run of inked rows. A QR block is ~200px
/// tall on a 62x29mm label; a single text line is at most ~60px (7px glyph
/// rows scaled by <= 8). This cleanly separates "has a QR" from "text only".
static int tallest_band(const helix::LabelBitmap& bmp) {
    int tallest = 0;
    for (const auto& band : row_bands(bmp))
        tallest = std::max(tallest, band.second - band.first + 1);
    return tallest;
}

TEST_CASE("LabelRenderer untracked narrow label omits QR and ID", "[label][untracked]") {
    // Narrow labels (<150px wide, e.g. Niimbot D110) render landscape then
    // rotate. The QR must be gone and the text must claim the freed width.
    helix::LabelSize d110{"D110", 96, 307, 203, 0x00, 12, 40};

    auto untracked =
        helix::LabelRenderer::render(make_untracked_spool(), helix::LabelPreset::STANDARD, d110);
    auto tracked =
        helix::LabelRenderer::render(make_tracked_spool(), helix::LabelPreset::STANDARD, d110);

    REQUIRE(untracked.width() == 96);
    REQUIRE(untracked.height() == 307);
    REQUIRE(has_black_pixels(untracked));
    REQUIRE(count_black_pixels(untracked) < count_black_pixels(tracked));
}

// Spool number prominence (prestonbrown/helixscreen#1491). The number is what
// a person reads off a label when picking a spool from a rack, so every layout
// prints it on its own line at least as large as the vendor line, never lets
// the weight/length line truncate it, and MINIMAL prints it beside the QR.

/// Row bands (as row_bands) restricted to columns x >= x_min, so the text
/// column beside a QR can be measured line by line.
static std::vector<std::pair<int, int>> row_bands_from(const helix::LabelBitmap& bmp, int x_min) {
    std::vector<std::pair<int, int>> bands;
    bool in_band = false;
    int start = 0;
    for (int y = 0; y < bmp.height(); y++) {
        bool black = false;
        for (int x = x_min; x < bmp.width() && !black; x++)
            black = bmp.get_pixel(x, y);
        if (black && !in_band) {
            in_band = true;
            start = y;
        } else if (!black && in_band) {
            in_band = false;
            bands.emplace_back(start, y - 1);
        }
    }
    if (in_band)
        bands.emplace_back(start, bmp.height() - 1);
    return bands;
}

/// Rightmost column of the QR code, which is always the leftmost ink on a
/// tracked label. A QR's first column is its finder patterns' outer edge:
/// solid from the QR's top row to its bottom row, and the QR is square, so
/// that column's ink height is the QR's width.
static int qr_right_edge(const helix::LabelBitmap& bmp) {
    for (int x = 0; x < bmp.width(); x++) {
        int top = -1, bottom = -1;
        for (int y = 0; y < bmp.height(); y++) {
            if (bmp.get_pixel(x, y)) {
                if (top < 0)
                    top = y;
                bottom = y;
            }
        }
        if (top >= 0)
            return x + (bottom - top + 1) - 1;
    }
    return -1;
}

struct LineMetrics {
    int scale; // font scale: band height / 7 glyph rows
    int cells; // characters drawn, from the band's horizontal extent
};

/// Metrics of one text line. Font: 5x7 glyphs, 1-cell gap, uniformly scaled,
/// so a full-height glyph band is 7 * scale rows and each character advances
/// 6 * scale columns. Digits, '#' and capitals all span 5 columns, so the
/// strings measured here round to their exact length.
static LineMetrics line_metrics(const helix::LabelBitmap& bmp, std::pair<int, int> band,
                                int x_min) {
    int scale = (band.second - band.first + 1) / 7;
    int left = bmp.width(), right = -1;
    for (int y = band.first; y <= band.second; y++) {
        for (int x = x_min; x < bmp.width(); x++) {
            if (bmp.get_pixel(x, y)) {
                left = std::min(left, x);
                right = std::max(right, x);
            }
        }
    }
    int cells = scale > 0 ? (right - left + 1 + scale) / (6 * scale) : 0;
    return {scale, cells};
}

/// Undo the 90° CW rotation narrow labels get, back to the composed landscape.
static helix::LabelBitmap unrotate(const helix::LabelBitmap& bmp) {
    return bmp.rotate_90_cw().rotate_90_cw().rotate_90_cw();
}

static helix::LabelSize niimbot_d110() {
    return {"D110", 96, 307, 203, 0x00, 12, 40};
}

/// Text lines to the right of the QR, top to bottom.
static std::vector<LineMetrics> text_lines(const helix::LabelBitmap& bmp) {
    int x_min = qr_right_edge(bmp) + 2;
    std::vector<LineMetrics> lines;
    for (const auto& band : row_bands_from(bmp, x_min))
        lines.push_back(line_metrics(bmp, band, x_min));
    return lines;
}

TEST_CASE("LabelRenderer omits the QR and number line only for an untracked spool",
          "[label][untracked][spool-number]") {
    struct Row {
        int id; ///< 0: no Spoolman record; negative: a preview/test label, which keeps a QR
        helix::LabelPreset preset;
        bool qr;
        size_t lines;    ///< beside the QR when there is one
        int first_cells; ///< characters in the first line
    };
    using P = helix::LabelPreset;
    const Row rows[] = {
        {0, P::STANDARD, false, 3, 8}, // vendor / material / weight
        {0, P::COMPACT, false, 2, 8},  // vendor / material, no "#0"
        {0, P::MINIMAL, false, 2, 8},  // QR-only has nothing to print, so COMPACT's text
        {-1, P::STANDARD, true, 4, 4}, // "TEST" where the number goes
        {-1, P::COMPACT, true, 3, 4},  {-1, P::MINIMAL, true, 1, 4},
    };
    for (const Row& row : rows) {
        CAPTURE(row.id, static_cast<int>(row.preset));
        SpoolInfo spool = make_untracked_spool();
        spool.id = row.id;
        auto label = helix::LabelRenderer::render(spool, row.preset, diecut_62x29());

        std::vector<LineMetrics> lines;
        if (row.qr) {
            REQUIRE(tallest_band(label) > 100);
            lines = text_lines(label);
        } else {
            REQUIRE(tallest_band(label) <= 70);
            for (const auto& band : row_bands(label))
                lines.push_back(line_metrics(label, band, 0));
        }
        REQUIRE(lines.size() == row.lines);
        CHECK(lines[0].cells == row.first_cells);
        if (row.id == 0 && row.preset == P::STANDARD) {
            // "800G" is 4 cells; with "  #0" appended it is 8.
            CHECK(lines[2].scale >= 2);
            CHECK(lines[2].cells <= 5);
        }
    }
}

TEST_CASE("LabelRenderer spool number leads STANDARD and COMPACT at the vendor scale",
          "[label][spool-number]") {
    const auto spool = make_tracked_spool(); // id 42 -> "#42" (3 cells); "HATCHBOX" is 8
    struct Row {
        helix::LabelSize size;
        bool landscape; ///< narrow tape: composed landscape, then rotated
    };
    const Row rows[] = {{diecut_62x29(), false},
                        {continuous_62mm(), false},
                        {continuous_29mm(), false},
                        {niimbot_d110(), true}};
    for (const Row& row : rows) {
        for (auto preset : {helix::LabelPreset::STANDARD, helix::LabelPreset::COMPACT}) {
            CAPTURE(row.size.name, static_cast<int>(preset));
            auto label = helix::LabelRenderer::render(spool, preset, row.size);
            REQUIRE(label.width() == row.size.width_px);
            if (row.size.height_px)
                REQUIRE(label.height() == row.size.height_px);
            auto lines = text_lines(row.landscape ? unrotate(label) : label);
            // Number / vendor / material+color, then the weight on STANDARD. The landscape
            // layout is the same for every preset. The number is never repeated at the end.
            const bool weight = row.landscape || preset == helix::LabelPreset::STANDARD;
            REQUIRE(lines.size() == (weight ? 4u : 3u));
            CHECK(lines[0].cells == 3);
            CHECK(lines[1].cells == 8);
            CHECK(lines[0].scale >= lines[1].scale);
            if (!row.landscape)
                CHECK(lines[0].scale >= 3);
        }
    }
}

TEST_CASE("LabelRenderer narrow column truncates weight before the spool number",
          "[label][spool-number]") {
    // 29mm tape: the text column fits 9 characters. "800G / 330M" is 11, so
    // it loses characters; "#42" must not lose any.
    auto spool = make_tracked_spool();
    spool.remaining_length_m = 330;

    auto label =
        helix::LabelRenderer::render(spool, helix::LabelPreset::STANDARD, continuous_29mm());
    auto lines = text_lines(label);
    REQUIRE(lines.size() == 4); // number / vendor / material+color / weight
    CHECK(lines[0].cells == 3);
    CHECK(lines[3].cells < 11);
    CHECK(lines[3].cells >= 4); // the weight itself is still there
}

TEST_CASE("LabelRenderer MINIMAL prints the spool number beside or below the QR",
          "[label][spool-number]") {
    struct Row {
        helix::LabelSize size;
        bool beside;    ///< false: no room, so below the QR
        bool landscape; ///< narrow tape: composed landscape, then rotated
        int min_scale;
        int max_height; ///< 0: not asserted
    };
    const Row rows[] = {
        {diecut_62x29(), true, false, 6, 0},
        {continuous_62mm(), true, false, 6, 300}, // 250px QR and margins
        {continuous_29mm(), false, false, 6, 0},
        {{"23x23mm", 202, 202, 300, 0x0B, 23, 23}, false, false, 3, 0}, // the QR shrinks
        {niimbot_d110(), true, true, 6, 0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.size.name);
        auto label = helix::LabelRenderer::render(make_tracked_spool(), helix::LabelPreset::MINIMAL,
                                                  row.size);
        REQUIRE(label.width() == row.size.width_px);
        if (row.size.height_px)
            REQUIRE(label.height() == row.size.height_px);
        if (row.max_height)
            CHECK(label.height() <= row.max_height);

        LineMetrics number{};
        if (row.beside) {
            auto lines = text_lines(row.landscape ? unrotate(label) : label);
            REQUIRE(lines.size() == 1);
            number = lines[0];
        } else {
            auto bands = row_bands(label);
            REQUIRE(bands.size() == 2); // QR block, then the number
            CHECK(bands[1].second - bands[1].first < bands[0].second - bands[0].first);
            number = line_metrics(label, bands[1], 0);
        }
        CHECK(number.cells == 3);
        CHECK(number.scale >= row.min_scale);
    }
}

using helix::LabelBitmap;

TEST_CASE("LabelBitmap stores a pixel in the right bit and ignores writes outside", "[label]") {
    struct Width {
        int pixels, bytes;
    };
    for (const Width w :
         {Width{1, 1}, Width{8, 1}, Width{9, 2}, Width{16, 2}, Width{17, 3}, Width{306, 39}}) {
        CAPTURE(w.pixels);
        CHECK(LabelBitmap::create(w.pixels, 1).row_byte_width() == w.bytes);
    }

    auto bmp = LabelBitmap::create(32, 16);
    REQUIRE(bmp.width() == 32);
    REQUIRE(bmp.height() == 16);
    REQUIRE_FALSE(bmp.empty());
    const auto black_pixels = [&bmp] {
        int n = 0;
        for (int y = 0; y < bmp.height(); ++y)
            for (int x = 0; x < bmp.width(); ++x)
                n += bmp.get_pixel(x, y) ? 1 : 0;
        return n;
    };
    CHECK(black_pixels() == 0);

    // Packing is MSB-first: pixel 0 is bit 7 of byte 0, pixel 8 bit 7 of byte 1.
    bmp.set_pixel(0, 0, true);
    CHECK(bmp.row_data(0)[0] == 0x80);
    bmp.set_pixel(7, 0, true);
    CHECK(bmp.row_data(0)[0] == 0x81);
    bmp.set_pixel(8, 0, true);
    CHECK(bmp.row_data(0)[1] == 0x80);
    bmp.set_pixel(31, 15, true);
    CHECK(bmp.get_pixel(31, 15));
    CHECK(black_pixels() == 4);
    bmp.set_pixel(31, 15, false);
    CHECK_FALSE(bmp.get_pixel(31, 15));

    const std::pair<int, int> outside[] = {{-1, 0}, {0, -1}, {32, 0}, {0, 16}};
    for (const auto& p : outside) {
        CAPTURE(p.first, p.second);
        bmp.set_pixel(p.first, p.second, true);
        CHECK_FALSE(bmp.get_pixel(p.first, p.second));
    }
    CHECK(black_pixels() == 3);

    bmp.fill(true);
    CHECK(black_pixels() == 32 * 16);
    bmp.fill(false);
    CHECK(black_pixels() == 0);
}

static helix::DiscoveredPrinter make_printer(const std::string& name,
                                             const std::string& hostname = "printer.local") {
    return {name, hostname, "192.168.1.100", 9100, ""};
}

TEST_CASE("label_printer_score ranks a printer by its name and hostname", "[label]") {
    struct Row {
        const char* name;
        const char* hostname;
        int score;
    };
    const Row rows[] = {
        {"Brother QL-820NWB", "printer.local", 100},
        {"QL-800", "printer.local", 100},
        {"brother ql-820nwb", "printer.local", 100},
        {"BROTHER QL-820NWB", "printer.local", 100},
        {"Brother TD-4550DNWB", "printer.local", 100},
        {"DYMO LabelWriter 450", "printer.local", 90},
        {"Zebra ZD421", "printer.local", 80},
        {"Some Label Maker", "printer.local", 70},
        {"Unknown Printer", "BRW123456.local", 50},
        {"Random Device", "printer.local", 10},
        {"HP LaserJet Pro", "printer.local", 0},
        {"Canon PIXMA G7020", "printer.local", 0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.name, row.hostname);
        CHECK(helix::label_printer_score(make_printer(row.name, row.hostname)) == row.score);
    }
}

TEST_CASE("pick_discovered_printer only replaces an automatic pick", "[label]") {
    const std::vector<helix::RankedNetworkPrinter> ranked = {
        {"192.168.1.205", "raw"}, // a label printer ranks first
        {"192.168.1.239", "ipp"},
        {"192.168.1.88", "ipp"},
    };
    struct Row {
        const char* name;
        const char* saved;
        const char* protocol;
        bool automatic;
        bool empty_list;
        int select, show;
    };
    const Row rows[] = {
        // IPP answered first and its printer was saved; the label printer ranks above it now.
        {"automatic pick beaten", "192.168.1.239", "ipp", true, false, 0, 0},
        {"nothing saved", "", "raw", true, false, 0, 0},
        {"automatic pick already best", "192.168.1.205", "raw", true, false, -1, 0},
        {"the user's choice stays", "192.168.1.88", "ipp", false, false, -1, 2},
        {"same address, other protocol", "192.168.1.205", "ipp", false, false, -1, -1},
        {"empty list", "", "raw", true, true, -1, -1},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto pick = helix::pick_discovered_printer(
            row.empty_list ? std::vector<helix::RankedNetworkPrinter>{} : ranked, row.saved,
            row.protocol, row.automatic);
        CHECK(pick.select == row.select);
        CHECK(pick.show == row.show);
    }
}

using namespace helix::ipp;

namespace {

/// Appends one attribute as the wire carries it; an empty name is another value of the last one.
void append_attr(std::vector<uint8_t>& out, uint8_t tag, const std::string& name,
                 const std::string& value) {
    out.push_back(tag);
    for (const std::string* part : {&name, &value}) {
        out.push_back(static_cast<uint8_t>(part->size() >> 8));
        out.push_back(static_cast<uint8_t>(part->size() & 0xFF));
        out.insert(out.end(), part->begin(), part->end());
    }
}

std::vector<uint8_t> response_header(StatusCode status, uint8_t request_id) {
    const auto code = static_cast<uint16_t>(status);
    return {0x02,
            0x00,
            static_cast<uint8_t>(code >> 8),
            static_cast<uint8_t>(code & 0xFF),
            0x00,
            0x00,
            0x00,
            request_id};
}

} // namespace

// The request and response share one binary layout, so parse_response() reads a request back:
// its status field is the operation code.
TEST_CASE("IppRequest encodes a Print-Job the parser reads back", "[label][ipp]") {
    IppRequest req = build_print_job("ipp://printer.local/ipp/print", "my-label",
                                     "image/pwg-raster", "na_letter_8.5x11in");
    req.add_boolean("yes", true);
    req.add_boolean("no", false);
    req.begin_job_attributes();
    req.add_integer("copies", 0x01020304);
    const std::vector<uint8_t> head = req.encode();
    const IppResponse read = parse_response(head);

    CHECK(read.version_major == 2);
    CHECK(read.version_minor == 0);
    CHECK(static_cast<uint16_t>(read.status) == static_cast<uint16_t>(Operation::PRINT_JOB));
    CHECK(read.request_id == 1);
    CHECK(head.back() == static_cast<uint8_t>(ValueTag::END_OF_ATTRIBUTES));
    // A printer refuses a request whose first group is not opened
    CHECK(head[8] == static_cast<uint8_t>(ValueTag::OPERATION_ATTRIBUTES));

    // RFC 8011: charset and language come first.
    REQUIRE(read.operation_attributes.size() >= 2);
    CHECK(read.operation_attributes[0].name == "attributes-charset");
    CHECK(read.operation_attributes[1].name == "attributes-natural-language");

    struct Row {
        const char* name;
        ValueTag tag;
        const char* text;
    };
    const Row rows[] = {
        {"attributes-charset", ValueTag::CHARSET, "utf-8"},
        {"attributes-natural-language", ValueTag::NATURAL_LANGUAGE, "en"},
        {"printer-uri", ValueTag::URI, "ipp://printer.local/ipp/print"},
        {"job-name", ValueTag::NAME_WITHOUT_LANGUAGE, "my-label"},
        {"document-format", ValueTag::MIME_MEDIA_TYPE, "image/pwg-raster"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const IppValue* value = read.find_attribute(row.name);
        REQUIRE(value != nullptr);
        CHECK(value->tag == row.tag);
        CHECK(value->as_string() == row.text);
    }
    CHECK(std::string(head.begin(), head.end()).find("na_letter_8.5x11in") != std::string::npos);
    REQUIRE(read.find_attribute("yes") != nullptr);
    CHECK(read.find_attribute("yes")->tag == ValueTag::BOOLEAN);
    CHECK(read.find_attribute("yes")->as_boolean());
    REQUIRE(read.find_attribute("no") != nullptr);
    CHECK_FALSE(read.find_attribute("no")->as_boolean());
    // media opens the job group, so everything added after it lands there.
    REQUIRE(read.job_attributes.size() == 4);
    CHECK(read.job_attributes[0].name == "media");
    CHECK(read.job_attributes[3].name == "copies");
    CHECK(read.job_attributes[3].tag == ValueTag::INTEGER);
    CHECK(read.job_attributes[3].as_integer() == 0x01020304);

    // The document follows the end tag.
    std::vector<uint8_t> expected = head;
    const std::vector<uint8_t> document = {0xDE, 0xAD, 0xBE, 0xEF};
    expected.insert(expected.end(), document.begin(), document.end());
    CHECK(req.encode_with_data(document) == expected);

    const IppResponse query =
        parse_response(build_get_printer_attributes("ipp://printer.local/ipp/print",
                                                    {"printer-state", "printer-state-reasons"})
                           .encode());
    CHECK(static_cast<uint16_t>(query.status) == 0x000B);
    const auto wanted = query.find_all("requested-attributes");
    REQUIRE(wanted.size() == 2);
    CHECK(wanted[0]->as_string() == "printer-state");
    CHECK(wanted[1]->as_string() == "printer-state-reasons");
    CHECK(parse_response(IppRequest(Operation::PRINT_JOB, 42).encode()).request_id == 42);
}

TEST_CASE("IppResponse parses grouped and multi-valued attributes", "[label][ipp]") {
    std::vector<uint8_t> raw = response_header(StatusCode::OK, 1);
    raw.push_back(0x01);
    append_attr(raw, 0x47, "attributes-charset", "utf-8");
    raw.push_back(0x04);
    append_attr(raw, 0x21, "printer-state", std::string("\0\0\0\3", 4));
    append_attr(raw, 0x44, "document-format-supported", "application/pdf");
    append_attr(raw, 0x44, "", "image/pwg-raster");
    raw.push_back(0x03);

    const IppResponse resp = parse_response(raw);
    CHECK(resp.is_success());
    CHECK(resp.request_id == 1);
    REQUIRE(resp.find_attribute("attributes-charset") != nullptr);
    CHECK(resp.find_attribute("attributes-charset")->as_string() == "utf-8");
    REQUIRE(resp.find_attribute("printer-state") != nullptr);
    CHECK(resp.find_attribute("printer-state")->as_integer() == 3);
    CHECK(resp.find_attribute("nonexistent") == nullptr);
    const auto all = resp.find_all("document-format-supported");
    REQUIRE(all.size() == 2);
    CHECK(all[0]->as_string() == "application/pdf");
    CHECK(all[1]->as_string() == "image/pwg-raster");

    std::vector<uint8_t> refused = response_header(StatusCode::CLIENT_NOT_FOUND, 7);
    refused.push_back(0x03);
    const IppResponse error = parse_response(refused);
    CHECK(error.status == StatusCode::CLIENT_NOT_FOUND);
    CHECK(error.request_id == 7);
    CHECK_FALSE(error.is_success());
}

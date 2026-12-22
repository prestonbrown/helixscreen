// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_thumbnail_selection.cpp
 * @brief Which thumbnail an unmeasured box takes, and the size a thumbnail is scaled to
 */

#include "../../include/moonraker_api.h"
#include "../../include/thumbnail_processor.h"
#include "../test_helpers/sample_checks.h"

#include "../catch_amalgamated.hpp"

using helix::ThumbnailProcessor;
using helix::ThumbnailSize;
using helix::ThumbnailTarget;

TEST_CASE("FileMetadata thumbnails: an unmeasured box takes the largest", "[assets]") {
    struct Thumb {
        const char* path;
        int width;
        int height;
    };
    struct Row {
        const char* name;
        std::vector<Thumb> thumbs;
        const char* chosen;
    };
    const std::vector<Row> rows = {
        {"no thumbnails", {}, ""},
        {"largest by pixels first", {{"a", 400, 300}, {"b", 300, 300}, {"c", 32, 32}}, "a"},
        {"largest by pixels last", {{"a", 32, 32}, {"b", 300, 300}, {"c", 400, 300}}, "c"},
        {"no sizes takes the first", {{"a", 0, 0}, {"b", 0, 0}}, "a"},
        {"a sized one beats an unsized one", {{"a", 0, 0}, {"b", 300, 300}}, "b"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        FileMetadata metadata;
        for (const auto& t : row.thumbs) {
            ThumbnailInfo info;
            info.relative_path = t.path;
            info.width = t.width;
            info.height = t.height;
            metadata.thumbnails.push_back(info);
        }
        CHECK(helix::select_and_resolve_thumbnail(metadata.thumbnails, "", 0, 0) == row.chosen);
    }
}

TEST_CASE("ThumbnailProcessor picks the target from the longer side", "[assets][processor]") {
    struct Row {
        int width;
        int height;
        ThumbnailSize size;
        int side;
    };
    const Row rows[] = {
        {480, 320, ThumbnailSize::Card, 120},   {481, 320, ThumbnailSize::Card, 160},
        {800, 800, ThumbnailSize::Card, 160},   {801, 600, ThumbnailSize::Card, 220},
        {600, 1024, ThumbnailSize::Card, 220},  {3840, 2160, ThumbnailSize::Card, 220},
        {0, 0, ThumbnailSize::Card, 120},       {-100, 480, ThumbnailSize::Card, 120},
        {800, -1, ThumbnailSize::Card, 120},    {480, 320, ThumbnailSize::Detail, 200},
        {800, 480, ThumbnailSize::Detail, 300}, {1024, 600, ThumbnailSize::Detail, 400},
        {0, 0, ThumbnailSize::Detail, 200},
    };
    for (const auto& row : rows) {
        INFO(row.width << "x" << row.height << " size " << static_cast<int>(row.size));
        auto target =
            ThumbnailProcessor::get_target_for_resolution(row.width, row.height, row.size);
        CHECK(target.width == row.side);
        CHECK(target.height == row.side);
        CHECK(target.color_format == 0x10);
    }
}

namespace {

// print_file_card.xml centers the art, then style_translate_y="#preview_offset_y"
// (-12% of the image's own height) lifts it clear of the metadata overlay. Returns
// the gap between the card's top edge and the art's top edge; negative means the
// top of the model is cropped.
double art_top_gap(int card_height, int side) {
    return (card_height - side) / 2.0 - 0.12 * side;
}

} // namespace

TEST_CASE("A Card target fits the measured card", "[assets][processor][1208]") {
    // Restore the ladder for every other test in the binary.
    struct HintReset {
        ~HintReset() {
            ThumbnailProcessor::set_card_size_hint(0, 0);
        }
    } reset;

    helix::test::SampleChecks samples;
    int cards = 0;
    for (int w = 130; w <= 230; w += 2) {
        for (int h = 90; h <= 260; h += 2) {
            auto target = ThumbnailProcessor::get_target_for_card(w, h);
            INFO("card " << w << "x" << h << " -> " << target.width << "x" << target.height);
            SAMPLE_REQUIRE(samples, target.width <= w, w * 1000 + h);
            SAMPLE_REQUIRE(samples, art_top_gap(h, target.height) >= 0.0, w * 1000 + h);
            // Sides snap to a multiple of 4 so the .bin cache stays small.
            SAMPLE_REQUIRE(samples, target.width % 4 == 0, w * 1000 + h);
            cards++;
        }
    }
    REQUIRE(cards == 51 * 86);
    samples.done(3 * static_cast<std::size_t>(cards));

    struct Row {
        const char* name;
        int width;
        int height;
        int side;
    };
    const Row rows[] = {
        {"ceiling", 400, 600, 220},
        {"floor", 20, 20, 64},
        {"zero", 0, 0, 120},
        {"negative", -138, -115, 120},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        auto target = ThumbnailProcessor::get_target_for_card(row.width, row.height);
        CHECK(target.width == row.side);
        CHECK(target.height == row.side);
        CHECK(target.color_format == 0x10);
    }

    // The hint applies to Card lookups only, and clearing it restores the ladder.
    ThumbnailProcessor::set_card_size_hint(0, 0);
    const auto ladder = ThumbnailProcessor::get_target_for_display(ThumbnailSize::Card);
    const auto detail = ThumbnailProcessor::get_target_for_display(ThumbnailSize::Detail);

    ThumbnailProcessor::set_card_size_hint(-5, 115);
    CHECK(ThumbnailProcessor::get_target_for_display(ThumbnailSize::Card) == ladder);

    ThumbnailProcessor::set_card_size_hint(138, 115);
    const auto hinted = ThumbnailProcessor::get_target_for_display(ThumbnailSize::Card);
    CHECK(hinted == ThumbnailProcessor::get_target_for_card(138, 115));
    CHECK_FALSE(hinted == ladder);
    CHECK(ThumbnailProcessor::get_target_for_display(ThumbnailSize::Detail) == detail);

    ThumbnailProcessor::set_card_size_hint(0, 0);
    CHECK(ThumbnailProcessor::get_target_for_display(ThumbnailSize::Card) == ladder);
}

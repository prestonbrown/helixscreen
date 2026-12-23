// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// select_thumbnail() is the one rule every surface uses to pick which of a
// file's thumbnails to fetch: the print-select grid and detail view (through
// FileMetadata), the home card and the history parse (through PrintHistoryJob).

#include "moonraker_types.h"
#include "print_history_parse.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

ThumbnailInfo thumb(const char* path, int w, int h) {
    ThumbnailInfo t;
    t.relative_path = path;
    t.width = w;
    t.height = h;
    return t;
}

std::string pick(const std::vector<ThumbnailInfo>& thumbs, int w, int h) {
    const ThumbnailInfo* t = select_thumbnail(thumbs, w, h);
    return t ? t->relative_path : "(none)";
}

} // namespace

TEST_CASE("select_thumbnail: the smallest entry that covers the box, else the largest",
          "[thumbnail][select_thumbnail]") {
    const std::vector<ThumbnailInfo> slicer = {thumb("32.png", 32, 32), thumb("300.png", 300, 300),
                                               thumb("160.png", 160, 160)};
    // A QIDI .gcode.3mf carries one plate.
    const std::vector<ThumbnailInfo> plate = {thumb("plate_1.png", 512, 512)};
    const std::vector<ThumbnailInfo> twins = {thumb("a.png", 200, 200), thumb("b.png", 200, 200)};
    const std::vector<ThumbnailInfo> unsized = {thumb("only.png", 0, 0)};
    const std::vector<ThumbnailInfo> none;
    struct Row {
        const char* name;
        const std::vector<ThumbnailInfo>& listed;
        int w;
        int h;
        const char* chosen;
    };
    const Row rows[] = {
        {"smallest cover", slicer, 100, 100, "160.png"},
        {"smallest cover of a wide box", slicer, 200, 120, "300.png"},
        {"exact fit", slicer, 160, 160, "160.png"},
        {"nothing covers", slicer, 400, 400, "300.png"},
        {"one axis is not the box", slicer, 301, 10, "300.png"},
        // An unmeasured widget takes the largest, not the smallest icon.
        {"unmeasured", slicer, 0, 0, "300.png"},
        {"one side unmeasured", slicer, 0, 100, "300.png"},
        {"negative box", slicer, -1, -1, "300.png"},
        {"single plate, small box", plate, 108, 160, "plate_1.png"},
        {"single plate, big box", plate, 900, 900, "plate_1.png"},
        {"empty list", none, 100, 100, "(none)"},
        {"tie", twins, 100, 100, "a.png"},
        {"tie, unmeasured", twins, 0, 0, "a.png"},
        {"no recorded size", unsized, 100, 100, "only.png"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(pick(row.listed, row.w, row.h) == row.chosen);
    }
}

TEST_CASE("history parse keeps every thumbnail, sized or not",
          "[thumbnail][select_thumbnail][history]") {
    auto job_with = [](nlohmann::json thumbs) {
        return helix::parse_history_job(
            nlohmann::json{{"job_id", "000001"},
                           {"filename", "sub/a.gcode"},
                           {"status", "completed"},
                           {"metadata", {{"thumbnails", std::move(thumbs)}}}});
    };
    const auto sized = job_with(nlohmann::json::array(
        {{{"relative_path", ".thumbs/a-32x32.png"}, {"width", 32}, {"height", 32}},
         {{"relative_path", ".thumbs/a-300x300.png"}, {"width", 300}, {"height", 300}}}));
    CHECK(helix::select_and_resolve_thumbnail(sized.thumbnails, helix::gcode_dir_of(sized.filename),
                                              0, 0) == "sub/.thumbs/a-300x300.png");

    // Slicers that omit the dimensions still name a thumbnail worth showing.
    const auto unsized = job_with(nlohmann::json::array({{{"relative_path", ".thumbs/a.png"}}}));
    CHECK(helix::select_and_resolve_thumbnail(unsized.thumbnails, "sub", 160, 160) ==
          "sub/.thumbs/a.png");
}

TEST_CASE("select_and_resolve_thumbnail: resolved against the gcode's own directory",
          "[thumbnail][select_thumbnail][subdir]") {
    const std::vector<ThumbnailInfo> one = {thumb(".thumbs/m.png", 300, 300)};
    CHECK(helix::select_and_resolve_thumbnail(one, "", 100, 100) == ".thumbs/m.png");
    CHECK(helix::select_and_resolve_thumbnail(one, helix::gcode_dir_of("a/b c/m.gcode"), 100,
                                              100) == "a/b c/.thumbs/m.png");
    CHECK(helix::gcode_dir_of("m.gcode").empty());
    CHECK(helix::select_and_resolve_thumbnail({}, "a", 100, 100).empty());
}

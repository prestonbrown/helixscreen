// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Panel DPI is measured (FBIOGET_VSCREENINFO, corrected against the true diagonal):
// most devices report a physical size that is wrong or absent, some plausibly so.

#include "board_identity.h"
#include "display_metrics.h"
#include "test_helpers/unique_temp_dir.h"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::DisplayMetrics;
using helix::DpiSource;
using helix::board::Board;

namespace {

/// A scale whose remaps land between rungs, for the font cases.
constexpr double kRemapScale = 1.578;

} // namespace

TEST_CASE("known panel mounts match the platform manifest", "[display_metrics][panel]") {
    // assets/config/platforms.json is the record of each measured panel; the table
    // here is its compiled copy for the boards that use it at runtime.
    const auto path = std::filesystem::current_path() / "assets" / "config" / "platforms.json";
    INFO("manifest path: " << path.string());
    std::ifstream f(path);
    REQUIRE(f.good());
    nlohmann::json manifest;
    f >> manifest;
    const auto& platforms = manifest.contains("platforms") ? manifest["platforms"] : manifest;
    for (const char* key : {"k1"}) {
        INFO("platform: " << key);
        const auto& panel = platforms.at(key).at("panel");
        const auto spec = DisplayMetrics::known_panel(helix::board::resolve(key));
        REQUIRE(spec.has_value());
        CHECK(spec->width_px == panel.at("width").get<int>());
        CHECK(spec->height_px == panel.at("height").get<int>());
        CHECK(spec->upright_rotation == panel.at("rotate").get<int>());
    }
    // Boards with no platform entry of their own are inline candidates of the unified build.
    for (Board board : {Board::Creator5, Board::Creator5Pro}) {
        const std::string key = helix::board::info(board).key;
        INFO("mips candidate: " << key);
        const nlohmann::json* panel = nullptr;
        for (const auto& candidate : platforms.at("mips").at("panel").at("candidates")) {
            if (candidate.is_object() && candidate.value("board", "") == key) {
                panel = &candidate;
            }
        }
        REQUIRE(panel != nullptr);
        const auto spec = DisplayMetrics::known_panel(board);
        REQUIRE(spec.has_value());
        CHECK(spec->width_px == panel->at("width").get<int>());
        CHECK(spec->height_px == panel->at("height").get<int>());
        CHECK(spec->upright_rotation == panel->at("rotate").get<int>());
    }
}

TEST_CASE("DPI comes from the override, then a trusted measurement, then the known panel",
          "[display_metrics][resolve]") {
    struct Row {
        const char* name;
        int override_dpi;
        std::optional<double> measured;
        Board board;
        DpiSource source;
        double dpi;
    };
    const Row rows[] = {
        {"user override", 300, 405.0, Board::Ad5m, DpiSource::UserOverride, 300.0},
        {"trusted measurement", 0, 405.0, Board::Ad5m, DpiSource::PlatformMeasured, 405.0},
        {"junk measurement", 0, 23.2, Board::K2, DpiSource::KnownPanel, 218.2},
        {"nothing known", 0, std::nullopt, Board::Generic, DpiSource::Fallback,
         DisplayMetrics::kReferenceDpi},
        {"out-of-range override", 5000, std::nullopt, Board::Generic, DpiSource::Fallback,
         DisplayMetrics::kReferenceDpi},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto r = DisplayMetrics::resolve_dpi(row.override_dpi, row.measured, row.board);
        CHECK(r.source == row.source);
        CHECK(r.dpi == Catch::Approx(row.dpi).margin(1.0));
    }
    // The fallback leaves sizing alone.
    CHECK(DisplayMetrics::ui_scale_for_dpi(DisplayMetrics::kReferenceDpi) == Catch::Approx(1.0));
}

TEST_CASE("a font name remaps to the nearest larger face of its own weight",
          "[display_metrics][font]") {
    struct Row {
        const char* face;
        double scale;
        const char* want;
    };
    const Row rows[] = {
        {"noto_sans_32", kRemapScale, "noto_sans_48"}, // 50.5
        {"noto_sans_40", kRemapScale, "noto_sans_64"}, // 63.1
        {"noto_sans_light_26", kRemapScale, "noto_sans_light_40"},
        {"noto_sans_light_20", kRemapScale, "noto_sans_light_32"},
        {"noto_sans_bold_40", kRemapScale, "noto_sans_bold_64"},
        {"noto_sans_bold_32", kRemapScale, "noto_sans_bold_48"},
        {"mdi_icons_64", kRemapScale, "mdi_icons_96"}, // icons have their own rungs
        // Every printer sits at 1.0.
        {"noto_sans_32", 1.0, "noto_sans_32"},
        {"noto_sans_light_26", 1.0, "noto_sans_light_26"},
        {"noto_sans_bold_40", 1.0, "noto_sans_bold_40"},
        {"mdi_icons_64", 1.0, "mdi_icons_64"},
        // Never smaller.
        {"noto_sans_64", 1.05, "noto_sans_64"},
        {"noto_sans_40", 0.5, "noto_sans_40"},
        // Unknown names pass through.
        {"some_custom_face", kRemapScale, "some_custom_face"},
        {"noname", kRemapScale, "noname"},
        {"trailing_", kRemapScale, "trailing_"},
        {"", kRemapScale, ""},
    };
    for (const Row& row : rows) {
        INFO(row.face << " x" << row.scale);
        CHECK(DisplayMetrics::scaled_font_name(row.face, row.scale) == row.want);
    }
}

TEST_CASE("the scale decision follows DPI, drawing surface, layout factor, setting and fit",
          "[display_metrics][decide_scale]") {
    constexpr int kAuto = DisplayMetrics::kScaleSettingAutomatic;
    struct Row {
        const char* name;
        int dpi_override;
        std::optional<double> measured;
        int native_w, native_h, width, height;
        int setting;
        double factor;
        double auto_scale, ui_scale;
        int lvgl_dpi; // 0: not pinned
    };
    constexpr auto kNone = std::nullopt;
    const Row rows[] = {
        // Galaxy Z Flip 7, 480 DPI native: the surface drawn on sets the DPI.
        {"drawn 2x", 0, 480.0, 2520, 1080, 1260, 540, kAuto, 1.0, 1.067, 1.067, 171},
        {"drawn natively", 0, 480.0, 2520, 1080, 2520, 1080, kAuto, 1.0, 2.0, 2.0, 0},
        {"--dpi names the surface", 200, 480.0, 2520, 1080, 1260, 540, kAuto, 1.0, 1.0, 1.0, 0},
        {"a stored percent wins", 0, 480.0, 2520, 1080, 1260, 540, 150, 1.0, 1.067, 1.5, 240},
        {"a Linux panel", 0, kNone, 0, 0, 800, 480, kAuto, 1.0, 1.0, 1.0, 160},
        // A layout factor keeps the size a pixel-doubling upscale gave.
        {"TV drawn 2x", 0, 320.0, 1920, 1080, 960, 540, kAuto, 1.0, 1.0, 1.0, 0},
        {"TV native", 0, 320.0, 1920, 1080, 1920, 1080, kAuto, 2.0, 2.0, 2.0, 320},
        {"TV, stored 75", 0, 320.0, 1920, 1080, 1920, 1080, 75, 2.0, 2.0, 1.5, 0},
        {"TV, stored 50", 0, 320.0, 1920, 1080, 1920, 1080, 50, 2.0, 2.0, 1.0, 0},
        {"hdpi tablet", 0, 240.0, 1920, 1200, 1920, 1200, kAuto, 1.5, 1.5, 1.5, 0},
        {"phone", 0, 420.0, 2400, 1080, 2400, 1080, kAuto, 2.0, 2.0, 2.0, 0},
        {"dense phone, capped", 0, 480.0, 3200, 1440, 3200, 1440, kAuto, 2.0, 2.0, 2.0, 0},
        // A DPI override takes no layout factor.
        {"low override", 160, 320.0, 1920, 1080, 1920, 1080, kAuto, 2.0, 1.0, 1.0, 0},
        {"high override", 450, 320.0, 1920, 1080, 1920, 1080, kAuto, 2.0, 2.0, 2.0, 0},
        // Smaller than the smallest layout (480x272): back to automatic.
        {"800x480 at 150", 0, kNone, 0, 0, 800, 480, 150, 1.0, 1.0, 1.5, 0},
        {"800x480 at 175", 0, kNone, 0, 0, 800, 480, 175, 1.0, 1.0, 1.0, 0},
        {"portrait at 150", 0, kNone, 0, 0, 480, 800, 150, 1.0, 1.0, 1.5, 0},
        {"1024x600 at 200", 0, kNone, 0, 0, 1024, 600, 200, 1.0, 1.0, 2.0, 0},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto d = DisplayMetrics::decide_scale(row.dpi_override, row.measured, row.native_w,
                                                    row.native_h, row.width, row.height,
                                                    Board::Generic, row.setting, row.factor);
        CHECK(d.auto_scale == Catch::Approx(row.auto_scale).epsilon(0.001));
        CHECK(d.ui_scale == Catch::Approx(row.ui_scale).epsilon(0.001));
        CHECK(d.layout_factor == Catch::Approx(row.factor));
        if (row.lvgl_dpi) {
            CHECK(d.lvgl_dpi == row.lvgl_dpi);
        }
    }
}

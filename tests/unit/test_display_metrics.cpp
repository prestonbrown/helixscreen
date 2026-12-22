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
using helix::PanelSpec;
using helix::board::Board;

namespace {

/// A scale whose remaps land between rungs, for the font cases.
constexpr double kRemapScale = 1.578;

} // namespace

TEST_CASE("the UI scale is 1.0 up to the deadband, then grows with DPI to the cap",
          "[display_metrics][dpi]") {
    const double edge = DisplayMetrics::kScaleDeadbandDpi;
    struct Row {
        const char* panel;
        double dpi, scale;
    };
    // The named panels are true DPI, corrected against measured diagonals; current
    // sizing on all of them is known-good.
    const Row rows[] = {
        {"below any real panel", 40.0, 1.0},
        {"96", 96.0, 1.0},
        {"CC1 480x272 107mm", 131.0, 1.0},
        {"SonicPad 1024x600 7in", 169.5, 1.0},
        {"CB1/HDMI5 800x480 127mm", 186.7, 1.0},
        {"Pi 800x480 115mm", 206.1, 1.0},
        {"K1C and K2 Plus 480x800 108.6mm", 218.2, 1.0},
        {"AD5M 800x480 107mm", 221.5, 1.0},
        {"the edge", edge, 1.0},
        {"just past the edge", edge + 0.01, 1.0},
        {"270", 270.0, 1.2},
        {"a phone", 405.0, 1.8},
        {"the cap", 450.0, 2.0},
        {"past the cap", 600.0, 2.0},
    };
    for (const Row& row : rows) {
        INFO(row.panel);
        CHECK(DisplayMetrics::ui_scale_for_dpi(row.dpi) ==
              Catch::Approx(row.scale).epsilon(0.0001));
    }
    double prev = 0.0;
    for (double dpi = 40.0; dpi <= 700.0; dpi += 5.0) {
        const double s = DisplayMetrics::ui_scale_for_dpi(dpi);
        INFO("dpi: " << dpi << " scale: " << s);
        REQUIRE(s >= prev);
        REQUIRE(s <= DisplayMetrics::kMaxScale);
        prev = s;
    }
}

TEST_CASE("a reported DPI is trusted only when plausible and not synthesized",
          "[display_metrics][dpi]") {
    struct Row {
        const char* report;
        double dpi;
        bool plausible, synthesized;
    };
    const Row rows[] = {
        {"K1C: zero, the honest 'unknown'", 0.0, false, false},
        {"CB1/HDMI5: 890x500mm for a 5in panel", 23.2, false, false},
        {"Snapmaker U1: 217x136mm on 480x320", 57.2, false, false},
        {"simpledrm", 96.0, true, true},
        {"CC1 under simpledrm", 96.3, true, true},
        {"131", 131.0, true, false},
        {"160", 160.0, true, false},
        {"a phone", 405.0, true, false},
    };
    for (const Row& row : rows) {
        INFO(row.report);
        CHECK(DisplayMetrics::dpi_is_plausible(row.dpi) == row.plausible);
        CHECK(DisplayMetrics::dpi_is_synthesized(row.dpi) == row.synthesized);
        CHECK(DisplayMetrics::dpi_is_trustworthy(row.dpi) == (row.plausible && !row.synthesized));
    }
}

TEST_CASE("each board's known panel gives its measured DPI, inside the deadband",
          "[display_metrics][panel]") {
    // A Pi, CB1 or x86 build drives a user-chosen display, so it has no entry; the AD5X
    // and Snapmaker U1 have no measured panel; the Creator 5 line's framebuffer and
    // mount are known but not its diagonal. A release K1 is the "mips" platform key, so
    // only the resolved board finds its row.
    struct Row {
        Board board;
        bool known;
        double dpi; // 0: sizes by the fallback
    };
    const Row rows[] = {
        {Board::Ad5m, true, 221.5}, {Board::Cc1, true, 131.0},  {Board::K1, true, 218.2},
        {Board::K2, true, 218.2},   {Board::Creator5, true, 0}, {Board::Creator5Pro, true, 0},
        {Board::Generic, false, 0}, {Board::Ad5x, false, 0},    {Board::SnapmakerU1, false, 0},
    };
    for (const Row& row : rows) {
        INFO("board: " << helix::board::info(row.board).key);
        const auto panel = DisplayMetrics::known_panel(row.board);
        CHECK(panel.has_value() == row.known);
        const auto r = DisplayMetrics::resolve_dpi(0, std::nullopt, row.board);
        if (row.dpi > 0) {
            REQUIRE(panel.has_value());
            CHECK(r.source == DpiSource::KnownPanel);
            CHECK(DisplayMetrics::dpi_of(*panel) == Catch::Approx(row.dpi).margin(1.0));
            // Adding a panel outside the deadband would resize a shipping device.
            CHECK(DisplayMetrics::ui_scale_for_dpi(DisplayMetrics::dpi_of(*panel)) ==
                  Catch::Approx(1.0));
        } else {
            CHECK(r.source == DpiSource::Fallback);
            CHECK(r.dpi == Catch::Approx(DisplayMetrics::kReferenceDpi));
        }
    }
}

TEST_CASE("a board's mount applies only to its own framebuffer", "[display_metrics][panel]") {
    // Those boards report no kernel panel_orientation, and a Z-Mod install writes no
    // preset rotation, so the board is the only source. Board::K1 is the mips
    // fall-through: an AD5X whose mod probe missed is 800x480, and a K2 SE or KE is
    // unmeasured, so another framebuffer runs the probe.
    struct Row {
        Board board;
        int width, height, mount;
    };
    const Row rows[] = {
        {Board::K1, 480, 800, 270},
        {Board::K1, 800, 480, -1},
        {Board::K1, 480, 272, -1},
        {Board::K1, 1024, 600, -1},
        {Board::K1, 0, 0, -1},
        {Board::Creator5, 480, 800, 90},
        {Board::Creator5, 800, 480, -1},
        {Board::Creator5Pro, 480, 800, 90},
        {Board::Creator5Pro, 800, 480, -1},
    };
    for (const Row& row : rows) {
        INFO(helix::board::info(row.board).key << " " << row.width << "x" << row.height);
        CHECK(DisplayMetrics::board_mount_rotation(row.board, row.width, row.height) == row.mount);
    }
}

TEST_CASE("each unified-build board resolves to its own first-boot mount",
          "[display_metrics][panel]") {
    // The AD5X and Creator 5 share one Ingenic SoC, so the board comes from the machine id
    // and the framebuffer geometry confirms the mount. Inside the Z-Mod chroot only
    // /usr/prog/config is bound and the machine id is VERSION_CODENAME's first word.
    namespace fs = std::filesystem;
    const fs::path base = helix::test::unique_temp_dir("helix-display-mount-test");
    const auto zmod_chroot = [&base](const char* dir, const char* codename) {
        const fs::path root = base / dir;
        fs::create_directories(root / "usr/prog/config");
        fs::create_directories(root / "etc");
        std::ofstream(root / "etc/os-release") << "VERSION_CODENAME=\"" << codename << "\"\n";
        return root.string();
    };
    struct Row {
        std::string root;
        Board board;
        int width, height, mount;
    };
    const Row rows[] = {
        {zmod_chroot("c5pro", "Creator5Pro 2.0.0"), Board::Creator5Pro, 480, 800, 90},
        {zmod_chroot("c5", "Creator5 2.0.0"), Board::Creator5, 480, 800, 90},
        {zmod_chroot("ad5x", "AD5X 1.1.6"), Board::Ad5x, 800, 480, -1},
        {(base / "k1").string(), Board::K1, 480, 800, 270},
    };
    fs::create_directories(base / "k1");
    for (const auto& row : rows) {
        INFO("root: " << row.root);
        const Board board = helix::board::resolve("mips", row.root);
        CHECK(board == row.board);
        CHECK(DisplayMetrics::board_mount_rotation(board, row.width, row.height) == row.mount);
    }
    std::error_code ec;
    fs::remove_all(base, ec);
}

TEST_CASE("a board with no known mount leaves orientation to the probe",
          "[display_metrics][panel]") {
    for (Board board :
         {Board::Generic, Board::Ad5m, Board::Ad5x, Board::Cc1, Board::K2, Board::SnapmakerU1}) {
        INFO("board: " << helix::board::info(board).key);
        const auto panel = DisplayMetrics::known_panel(board);
        const int w = panel ? panel->width_px : 480;
        const int h = panel ? panel->height_px : 800;
        CHECK(DisplayMetrics::board_mount_rotation(board, w, h) == -1);
    }
}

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

TEST_CASE("K1 presets leave the panel mount to the board table", "[display_metrics][panel]") {
    // A preset applies after Moonraker connects, and on any box that detects as a
    // K1. The mount belongs to the geometry-checked board table alone.
    for (const char* name : {"k1", "k1c"}) {
        INFO("preset: " << name);
        const auto path = std::filesystem::current_path() / "assets" / "config" / "presets" /
                          (std::string(name) + ".json");
        std::ifstream f(path);
        REQUIRE(f.good());
        nlohmann::json preset;
        f >> preset;
        const auto display = preset.value("display", nlohmann::json::object());
        CHECK_FALSE(display.contains("rotate"));
        CHECK_FALSE(display.contains("rotation_probed"));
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

TEST_CASE("scaled_px rounds and never returns zero for a positive input",
          "[display_metrics][dpi]") {
    REQUIRE(DisplayMetrics::scaled_px(100, 1.0) == 100);
    REQUIRE(DisplayMetrics::scaled_px(100, 1.578) == 158);
    REQUIRE(DisplayMetrics::scaled_px(3, 1.0) == 3);
    // A 1px hairline must survive scaling rather than collapsing away.
    REQUIRE(DisplayMetrics::scaled_px(1, 1.0) >= 1);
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

TEST_CASE("active scale defaults to 1.0 and rejects shrinking values", "[display_metrics][scale]") {
    DisplayMetrics::set_active_scale(1.5);
    REQUIRE(DisplayMetrics::active_scale() == Catch::Approx(1.5));

    // Anything that would shrink the UI is refused, so a bad stored setting
    // cannot make the whole interface smaller than authored.
    DisplayMetrics::set_active_scale(0.4);
    REQUIRE(DisplayMetrics::active_scale() == Catch::Approx(1.0));

    DisplayMetrics::set_active_scale(std::nan(""));
    REQUIRE(DisplayMetrics::active_scale() == Catch::Approx(1.0));

    DisplayMetrics::set_active_scale(1.0); // restore for other tests
}

TEST_CASE("the stored UI scale is a percentage of the device's normal size, or Automatic",
          "[display_metrics][scale]") {
    constexpr int kAuto = DisplayMetrics::kScaleSettingAutomatic;
    struct Row {
        const char* name;
        int setting;
        double auto_scale, factor, want;
    };
    const Row rows[] = {
        {"Automatic", kAuto, 1.578, 1.0, 1.578},
        {"Automatic on a printer", kAuto, 1.0, 1.0, 1.0},
        {"explicit wins", 125, 1.578, 1.0, 1.25},
        {"the maximum", 200, 1.0, 1.0, 2.0},
        {"100 pins a high-DPI panel to authored size", 100, 1.578, 1.0, 1.0},
        // Out of range is corrupt or hand-edited: Automatic, never clamped.
        {"below range", 49, 1.578, 1.0, 1.578},
        {"above range", 201, 1.578, 1.0, 1.578},
        {"negative", -1, 1.578, 1.0, 1.578},
        // An Android TV with a layout factor of 2; the result stays in [1, kMaxScale].
        {"TV 100", 100, 2.0, 2.0, 2.0},
        {"TV 75", 75, 2.0, 2.0, 1.5},
        {"TV 50", 50, 2.0, 2.0, 1.0},
        {"TV 150", 150, 2.0, 2.0, 2.0},
        {"floor", 50, 1.0, 1.0, 1.0},
        {"printer 150", 150, 1.0, 1.0, 1.5},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(DisplayMetrics::scale_for_setting(row.setting, row.auto_scale, row.factor) ==
              Catch::Approx(row.want));
    }
    CHECK(DisplayMetrics::kMaxScaleSettingPercent ==
          static_cast<int>(DisplayMetrics::kMaxScale * 100));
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

TEST_CASE("a bad auto scale cannot shrink the UI below authored size", "[display_metrics][scale]") {
    // scale_for_setting is the last gate before set_active_scale, so it holds
    // the same never-shrink floor rather than trusting its caller.
    REQUIRE(DisplayMetrics::scale_for_setting(DisplayMetrics::kScaleSettingAutomatic, 0.4) ==
            Catch::Approx(1.0));
    REQUIRE(DisplayMetrics::scale_for_setting(DisplayMetrics::kScaleSettingAutomatic,
                                              std::nan("")) == Catch::Approx(1.0));
}

TEST_CASE("the auto scale survives being overridden", "[display_metrics][scale]") {
    // The settings UI renders "Automatic (158%)" from this, so it has to stay
    // readable after an explicit setting has taken over active_scale().
    DisplayMetrics::set_auto_scale(1.578);
    DisplayMetrics::set_active_scale(DisplayMetrics::scale_for_setting(125, 1.578));

    REQUIRE(DisplayMetrics::active_scale() == Catch::Approx(1.25));
    REQUIRE(DisplayMetrics::auto_scale() == Catch::Approx(1.578));

    DisplayMetrics::set_auto_scale(1.0); // restore for other tests
    DisplayMetrics::set_active_scale(1.0);
}

TEST_CASE("an upscaled logical surface is scaled by its own pixel density",
          "[display_metrics][logical_dpi]") {
    // Galaxy Z Flip 7: a 480 DPI 2520x1080 panel the Android SDL driver draws at
    // 1260x540 and doubles. The logical pixel is 240 DPI, which sits just past
    // the deadband; the native figure would nearly double the UI.
    const double flip = DisplayMetrics::logical_dpi(480.0, 2520, 1080, 1260, 540);
    CHECK(flip == Catch::Approx(240.0));
    CHECK(DisplayMetrics::ui_scale_for_dpi(flip) == Catch::Approx(1.067).epsilon(0.001));
    CHECK(DisplayMetrics::ui_scale_for_dpi(480.0) > 1.8);

    // The panel's orientation and the surface's need not agree.
    CHECK(DisplayMetrics::logical_dpi(480.0, 1080, 2520, 1260, 540) == Catch::Approx(240.0));

    // A 3x surface, and a native one, which is the identity.
    CHECK(DisplayMetrics::logical_dpi(450.0, 3200, 1440, 1066, 480) ==
          Catch::Approx(450.0 / 3.0).epsilon(0.01));
    CHECK(DisplayMetrics::logical_dpi(200.0, 1920, 1200, 1920, 1200) == Catch::Approx(200.0));

    // Without both sizes there is nothing to convert by.
    CHECK(DisplayMetrics::logical_dpi(480.0, 0, 0, 1260, 540) == Catch::Approx(480.0));
    CHECK(DisplayMetrics::logical_dpi(480.0, 2520, 1080, 0, 540) == Catch::Approx(480.0));
}

// scripts/translations/font_scale_reach.txt records, for every face that takes a
// CJK fallback, each face scaled_font_name() can step it up to at a UI scale in
// [1, kMaxScale]: the stored setting takes any percent in that range and the
// automatic scale is continuous. The CJK filename bake and the release prune
// read it, so a glyph bin exists for every size the runtime can reach.
// HELIX_UPDATE_GOLDEN=1 rewrites it.
TEST_CASE("DisplayMetrics: the scaled-font reach file matches scaled_font_name",
          "[display_metrics][cjk_filename]") {
#ifndef HELIX_MAX_FONT_TIER
#define HELIX_MAX_FONT_TIER 6
#endif
    std::vector<std::string> faces;
#define HELIX_CJK_FACE(face, bin, px) faces.emplace_back(#face);
#include "cjk_font_faces.inc"
#undef HELIX_CJK_FACE
    REQUIRE(faces.size() == 37);

    auto px_of = [](const std::string& face) {
        return std::stoi(face.substr(face.rfind('_') + 1));
    };
    std::string expected;
    for (const auto& face : faces) {
        std::set<std::pair<int, std::string>> reach{{px_of(face), face}};
        const int top = static_cast<int>(DisplayMetrics::kMaxScale * 1000);
        for (int milli = 1000; milli <= top; ++milli) {
            const std::string scaled = DisplayMetrics::scaled_font_name(face, milli / 1000.0);
            reach.insert({px_of(scaled), scaled});
        }
        expected += face + ":";
        for (const auto& entry : reach)
            expected += " " + entry.second;
        expected += "\n";
    }

    const std::string path = "scripts/translations/font_scale_reach.txt";
    if (std::getenv("HELIX_UPDATE_GOLDEN")) {
        std::ofstream(path) << expected;
        WARN("rewrote " << path);
        return;
    }
    std::ifstream in(path);
    REQUIRE(in.good());
    const std::string actual((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
    CHECK(actual == expected);
}

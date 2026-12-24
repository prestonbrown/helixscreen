// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_prerendered_images.cpp
 * @brief Unit tests for pre-rendered image path selection
 *
 * Selection of pre-rendered image sizes and the caches built from them
 */

#include "../../include/lvgl_image_writer.h"
#include "../../include/prerendered_images.h"
#include "../../include/printer_image_manager.h"
#include "core/data_root_resolver.h"
#include "helix_fs.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("A full filament palette still names a cache file the filesystem accepts",
          "[assets][printer][cache][filament_image]") {
    PrinterImageFilamentPalette palette{};
    for (size_t i = 0; i < PrinterImageFilamentPalette::kMaxSlots; ++i) {
        REQUIRE(palette.set(i, {0xabcdef, true, true}));
    }
    const std::string path = get_cached_printer_image_path(
        "A:assets/images/printers/flashforge-adventurer-5x.png", 9999, 9999, palette);
    const std::string name = path.substr(path.rfind('/') + 1);
    REQUIRE(name.find("-filament-") != std::string::npos);
    // NAME_MAX is 255 on every filesystem the cache lives on; a printer
    // basename 32 bytes longer than this one must still fit.
    CHECK(name.size() + 32 <= 255);
}

namespace helix {
class PrinterImageManagerTestAccess {
  public:
    static int invalidate_printer_image_cache(const std::string& source_image_path) {
        return PrinterImageManager::invalidate_printer_image_cache(source_image_path);
    }
};
} // namespace helix

// An install that carries one prerendered tier still draws on a display that asks for the other.
TEST_CASE("Printer art falls back to the tier that is installed", "[assets][printer][fallback]") {
    const auto tmp = std::filesystem::temp_directory_path() /
                     ("helix_tier_fallback_" + std::to_string(::getpid()));
    struct Cleanup {
        std::string root = helix::asset_root();
        std::filesystem::path dir;
        ~Cleanup() {
            helix::set_asset_root(root);
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{helix::asset_root(), tmp};
    const auto printers = tmp / "assets/images/printers";
    std::filesystem::create_directories(printers / "prerendered");
    helix::set_asset_root(tmp.string());
    const auto touch = [&](const std::filesystem::path& rel) {
        std::ofstream(printers / rel) << "x";
    };
    const auto ends_with = [](const std::string& s, const std::string& tail) {
        return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
    };

    SECTION("a printer with only the 150px tier, asked for 300px") {
        touch("prerendered/testbot-150.bin");
        touch("testbot.png");
        CHECK(ends_with(get_prerendered_printer_path("testbot", 800), "testbot-150.bin"));
    }

    SECTION("a printer with only the 300px tier, asked for 150px") {
        touch("prerendered/testbot-300.bin");
        CHECK(ends_with(get_prerendered_printer_path("testbot", 480), "testbot-300.bin"));
    }

    SECTION("the requested tier wins over the other") {
        touch("prerendered/testbot-150.bin");
        touch("prerendered/testbot-300.bin");
        CHECK(ends_with(get_prerendered_printer_path("testbot", 480), "testbot-150.bin"));
        CHECK(ends_with(get_prerendered_printer_path("testbot", 800), "testbot-300.bin"));
    }

    SECTION("a printer with no art draws the generic frame from the tier that is installed") {
        touch("prerendered/generic-corexy-150.bin");
        touch("generic-corexy.png");
        CHECK(ends_with(get_prerendered_printer_path("no-such-printer", 800),
                        "generic-corexy-150.bin"));
    }
}

namespace {

/// Solid-colour ARGB8888 .bin at `printers/prerendered/<stem>-<tier>.bin`.
void write_tier_bin(const std::filesystem::path& printers_dir, const std::string& stem, int tier,
                    int px, uint8_t r, uint8_t g, uint8_t b) {
    std::filesystem::create_directories(printers_dir / "prerendered");
    std::vector<uint8_t> pixels(static_cast<size_t>(px) * px * 4);
    for (size_t i = 0; i < pixels.size(); i += 4) {
        pixels[i + 0] = b; // LVGL ARGB8888 is BGRA in memory
        pixels[i + 1] = g;
        pixels[i + 2] = r;
        pixels[i + 3] = 0xFF;
    }
    const std::string path =
        (printers_dir / "prerendered" / (stem + "-" + std::to_string(tier) + ".bin")).string();
    REQUIRE(helix::write_lvgl_bin(path, px, px, 0x10, pixels.data(), pixels.size()));
}

/// Reads the centre pixel of a generated ARGB8888 cache image as {r,g,b}.
std::array<uint8_t, 3> centre_rgb(const std::string& bin_path, int w, int h) {
    std::ifstream f(bin_path, std::ios::binary);
    REQUIRE(f.good());
    f.seekg(0, std::ios::end);
    const auto total = static_cast<size_t>(f.tellg());
    const size_t pixel_bytes = static_cast<size_t>(w) * h * 4;
    REQUIRE(total >= pixel_bytes);
    f.seekg(static_cast<std::streamoff>(total - pixel_bytes)); // skip whatever header precedes
    std::vector<uint8_t> px(pixel_bytes);
    f.read(reinterpret_cast<char*>(px.data()), static_cast<std::streamsize>(pixel_bytes));
    const size_t centre = ((static_cast<size_t>(h) / 2) * w + (static_cast<size_t>(w) / 2)) * 4;
    return {px[centre + 2], px[centre + 1], px[centre + 0]}; // BGRA -> RGB
}

} // namespace

// The prerendered tiers are 150px and 300px, but the home widget is far larger on a
// big display (~667x455 at 1024x600). Enlarging the tier bakes blur into a cache that
// is then kept forever, while the full-resolution PNG sits unused beside it. These
// pin which source is chosen, by giving the two sources different colours: red .bin,
// blue .png. Revert the selection and the upscale case goes red.
TEST_CASE("Cache larger than the prerendered tier is sourced from the PNG",
          "[assets][printer][cache]") {
    const auto tmp =
        std::filesystem::temp_directory_path() / ("helix_cache_src_" + std::to_string(::getpid()));
    const auto printers = tmp / "printers";
    std::filesystem::create_directories(printers);

    write_tier_bin(printers, "testbot", 300, 32, 0xFF, 0x00, 0x00); // RED tier
    // BLUE full-resolution PNG (512px, larger than the 300px tier). Shipped as a
    // fixture because the tree vendors stb_image but not stb_image_write, so a test
    // cannot synthesise a PNG in-process.
    // Repo-root-relative, matching the convention in test_filament_catalog.cpp; the
    // suite is run from the repo root.
    const std::filesystem::path fixture = "tests/fixtures/printer_images/blue_source.png";
    REQUIRE(std::filesystem::exists(fixture));
    std::filesystem::copy_file(fixture, printers / "testbot.png",
                               std::filesystem::copy_options::overwrite_existing);

    const std::string tier_bin = (printers / "prerendered" / "testbot-300.bin").string();

    SECTION("upscaling past the tier uses the PNG") {
        const std::string out = (tmp / "big.bin").string();
        REQUIRE(generate_cached_printer_image(tier_bin, 640, 640, out));
        const auto rgb = centre_rgb(out, 640, 640);
        INFO("expected blue (from the PNG), got r=" << +rgb[0] << " g=" << +rgb[1]
                                                    << " b=" << +rgb[2]);
        CHECK(rgb[2] > 0xA0); // blue dominant
        CHECK(rgb[0] < 0x60);
    }

    SECTION("downscaling still uses the cheaper prerendered tier") {
        const std::string out = (tmp / "small.bin").string();
        REQUIRE(generate_cached_printer_image(tier_bin, 100, 100, out));
        const auto rgb = centre_rgb(out, 100, 100);
        INFO("expected red (from the .bin), got r=" << +rgb[0] << " g=" << +rgb[1]
                                                    << " b=" << +rgb[2]);
        CHECK(rgb[0] > 0xA0); // red dominant
        CHECK(rgb[2] < 0x60);
    }

    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// Cache naming and invalidation

// import_image() invalidates the sizes it just rewrote. Deleting the caches of the
// neighbouring source images costs each of them a full regeneration on the next
// refresh, for a file nobody touched.
TEST_CASE("Invalidating a printer PNG spares the prerendered variants' caches",
          "[assets][printer][cache]") {
    const std::string stem = "helix_inval_" + std::to_string(::getpid());
    const std::filesystem::path cache_dir = get_printer_image_cache_dir();
    REQUIRE_FALSE(cache_dir.empty());

    // Entries named the way get_cached_printer_image_path() names them. Invalidation
    // matches on the filename and never reads the contents.
    const auto png_entry = cache_dir / (stem + "-233x209-1700000000-4096.bin");
    const auto tier300_entry = cache_dir / (stem + "-300-233x209-1700000001-4096.bin");
    const auto tier150_entry = cache_dir / (stem + "-150-120x100-1700000002-2048.bin");
    for (const auto& entry : {png_entry, tier300_entry, tier150_entry}) {
        std::ofstream(entry, std::ios::binary) << "cached pixels";
        REQUIRE(std::filesystem::exists(entry));
    }

    CHECK(PrinterImageManagerTestAccess::invalidate_printer_image_cache(
              "A:assets/images/printers/" + stem + ".png") == 1);
    CHECK_FALSE(std::filesystem::exists(png_entry));
    CHECK(std::filesystem::exists(tier300_entry));
    CHECK(std::filesystem::exists(tier150_entry));

    // Each prerendered variant still owns, and can still clear, its own entries.
    CHECK(PrinterImageManagerTestAccess::invalidate_printer_image_cache(
              "A:assets/images/printers/prerendered/" + stem + "-300.bin") == 1);
    CHECK_FALSE(std::filesystem::exists(tier300_entry));
    CHECK(std::filesystem::exists(tier150_entry));

    std::error_code ec;
    std::filesystem::remove(tier150_entry, ec);
}

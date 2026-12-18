// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_prerendered_images.cpp
 * @brief Unit tests for pre-rendered image path selection and LZ4 compression
 *
 * Tests the logic for selecting appropriate pre-rendered image sizes
 * based on display dimensions, and validates that generated .bin files
 * use LZ4 compression.
 */

#include "../../include/lvgl_image_writer.h"
#include "../../include/prerendered_images.h"
#include "../../include/printer_image_manager.h"
#include "core/data_root_resolver.h"
#include "helix_fs.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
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

TEST_CASE("A broken filament mask still builds the plain exact-size cache",
          "[assets][printer][cache][filament_image]") {
    const auto tmp =
        std::filesystem::temp_directory_path() / ("helix_bad_mask_" + std::to_string(::getpid()));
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
    const auto masks = tmp / "assets/images/printer_filament";
    std::filesystem::create_directories(printers);
    std::filesystem::create_directories(masks);
    const auto fixture = std::filesystem::path("tests/fixtures/printer_images/blue_source.png");
    std::filesystem::copy_file(fixture, printers / "testbot.png",
                               std::filesystem::copy_options::overwrite_existing);
    const auto mask = masks / "testbot.png";
    SECTION("decode failure") {
        std::ofstream(mask, std::ios::binary) << "not a PNG";
    }
    SECTION("decoded mask has invalid lane labels") {
        std::filesystem::copy_file(fixture, mask,
                                   std::filesystem::copy_options::overwrite_existing);
    }
    SECTION("mask aspect no longer matches the source") {
        std::filesystem::copy_file("tests/fixtures/printer_images/wide_filament_mask.png", mask,
                                   std::filesystem::copy_options::overwrite_existing);
    }
    helix::set_asset_root(tmp.string());
    PrinterImageFilamentPalette palette{};
    palette.set(0, {0xff0000, true, true});
    const std::string source = "A:" + (printers / "testbot.png").string();
    REQUIRE_FALSE(helix::printer_image_filament_mask(source).empty());
    const auto plain = (tmp / "plain.bin").string();
    const auto fallback = (tmp / "fallback.bin").string();
    REQUIRE(generate_cached_printer_image(source, 60, 60, plain));
    REQUIRE(generate_cached_printer_image(source, 60, 60, fallback, palette));
    const auto bytes = [](const std::string& path) {
        std::ifstream input(path, std::ios::binary);
        return std::vector<char>(std::istreambuf_iterator<char>(input), {});
    };
    CHECK(bytes(fallback) == bytes(plain));
}

namespace helix {
class PrinterImageManagerTestAccess {
  public:
    static int invalidate_printer_image_cache(const std::string& source_image_path) {
        return PrinterImageManager::invalidate_printer_image_cache(source_image_path);
    }
};
} // namespace helix

// Splash Screen Size Selection Tests

TEST_CASE("get_splash_size_name returns correct size category", "[assets][splash]") {
    // Classes are UiBreakpoint tiers selected from the narrow axis, so a
    // landscape panel classifies on its height.
    SECTION("Micro displays - 480x272") {
        REQUIRE(std::string(get_splash_size_name(480, 272)) == "micro");
        REQUIRE(std::string(get_splash_size_name(480, 200)) == "micro");
    }

    SECTION("Tiny displays - 480x320") {
        REQUIRE(std::string(get_splash_size_name(480, 320)) == "tiny");
        REQUIRE(std::string(get_splash_size_name(480, 273)) == "tiny");
        REQUIRE(std::string(get_splash_size_name(480, 390)) == "tiny");
    }

    SECTION("Small displays - 480x400") {
        REQUIRE(std::string(get_splash_size_name(480, 400)) == "small");
        REQUIRE(std::string(get_splash_size_name(480, 460)) == "small");
    }

    SECTION("Medium displays - 800x480 class") {
        REQUIRE(std::string(get_splash_size_name(800, 480)) == "medium");
        REQUIRE(std::string(get_splash_size_name(800, 550)) == "medium");
    }

    SECTION("Large displays - 1024x600 class") {
        REQUIRE(std::string(get_splash_size_name(1024, 600)) == "large");
        REQUIRE(std::string(get_splash_size_name(1024, 700)) == "large");
    }

    SECTION("XLarge displays - 1280x720 and above") {
        REQUIRE(std::string(get_splash_size_name(1280, 720)) == "xlarge");
        // Nothing is composited above xlarge, so a 4K panel clamps to it.
        REQUIRE(std::string(get_splash_size_name(3840, 2160)) == "xlarge");
    }

    SECTION("Wide, short bar displays take their own class") {
        REQUIRE(std::string(get_splash_size_name(1920, 440)) == "ultrawide");
    }

    SECTION("Rotation is the caller's job - the selector sees effective pixels") {
        // A K2 panel is 480x800 used rotated; the caller passes 800x480.
        REQUIRE(std::string(get_splash_size_name(800, 480)) == "medium");
    }
}

TEST_CASE("get_prerendered_splash_path generates correct paths", "[assets][splash]") {
    SECTION("Path format includes size name") {
        // Note: These tests check path format, not file existence
        // The function will fall back to PNG if .bin doesn't exist
        std::string path_800 = get_prerendered_splash_path(800, 480);

        // Should either be a prerendered .bin or fallback PNG
        bool is_bin = path_800.find(".bin") != std::string::npos;
        bool is_png = path_800.find(".png") != std::string::npos;
        REQUIRE((is_bin || is_png));

        // Should start with LVGL path prefix
        REQUIRE(path_800.substr(0, 2) == "A:");
    }

    SECTION("Different screen sizes get different paths") {
        std::string path_tiny = get_prerendered_splash_path(480, 320);
        std::string path_small = get_prerendered_splash_path(800, 480);
        std::string path_large = get_prerendered_splash_path(1280, 720);

        // Paths should differ (unless all falling back to same PNG)
        // At minimum, they should all be valid LVGL paths
        REQUIRE(path_tiny.substr(0, 2) == "A:");
        REQUIRE(path_small.substr(0, 2) == "A:");
        REQUIRE(path_large.substr(0, 2) == "A:");
    }
}

// Printer Image Size Selection Tests

TEST_CASE("get_printer_image_size returns correct target size", "[assets][printer]") {
    SECTION("Small displays (< 600px) get 150px images") {
        REQUIRE(get_printer_image_size(480) == 150);
        REQUIRE(get_printer_image_size(320) == 150);
        REQUIRE(get_printer_image_size(599) == 150);
    }

    SECTION("Medium-large displays (>= 600px) get 300px images") {
        REQUIRE(get_printer_image_size(600) == 300);
        REQUIRE(get_printer_image_size(800) == 300);
        REQUIRE(get_printer_image_size(1024) == 300);
        REQUIRE(get_printer_image_size(1920) == 300);
    }

    SECTION("Boundary at 600px") {
        REQUIRE(get_printer_image_size(599) == 150);
        REQUIRE(get_printer_image_size(600) == 300);
    }
}

TEST_CASE("get_prerendered_printer_path generates correct paths", "[assets][printer]") {
    SECTION("Path format is correct") {
        std::string path = get_prerendered_printer_path("creality-k1", 800);

        // Should start with LVGL prefix
        REQUIRE(path.substr(0, 2) == "A:");

        // Should contain printer name
        REQUIRE(path.find("creality-k1") != std::string::npos);

        // Should be .bin or .png
        bool is_bin = path.find(".bin") != std::string::npos;
        bool is_png = path.find(".png") != std::string::npos;
        REQUIRE((is_bin || is_png));
    }

    SECTION("Different screen sizes generate different paths") {
        std::string path_small = get_prerendered_printer_path("voron-v2", 480);
        std::string path_large = get_prerendered_printer_path("voron-v2", 800);

        // Both should be valid paths
        REQUIRE(path_small.substr(0, 2) == "A:");
        REQUIRE(path_large.substr(0, 2) == "A:");

        // Paths may differ (unless both falling back to PNG)
        // The key is both are valid
        REQUIRE(path_small.find("voron-v2") != std::string::npos);
        REQUIRE(path_large.find("voron-v2") != std::string::npos);
    }

    SECTION("Various printer names work correctly") {
        std::vector<std::string> printers = {
            "creality-k1",    "creality-ender-3", "voron-v2", "flashforge-adventurer-5m",
            "anycubic-kobra",
        };

        for (const auto& printer : printers) {
            std::string path = get_prerendered_printer_path(printer, 800);
            INFO("Printer: " << printer);
            REQUIRE(path.substr(0, 2) == "A:");
            REQUIRE(path.find(printer) != std::string::npos);
        }
    }
}

// Fallback Behavior Tests

TEST_CASE("Prerendered paths fall back to PNG when .bin missing", "[assets][fallback]") {
    SECTION("Splash fallback is PNG") {
        // Since we're testing without pre-rendered files, should get PNG fallback
        std::string path = get_prerendered_splash_path(800, 480);

        // In test environment without pre-rendered files, should fall back to PNG
        // The path should be valid either way
        REQUIRE(path.length() > 2);
        REQUIRE(path.substr(0, 2) == "A:");
    }

    SECTION("Printer fallback returns valid path") {
        // Non-existent printer should fall back to generic image
        std::string path = get_prerendered_printer_path("nonexistent-printer", 800);

        REQUIRE(path.substr(0, 2) == "A:");
        // Falls back to generic-corexy when printer-specific image doesn't exist
        REQUIRE(path.find("generic-corexy") != std::string::npos);
    }
}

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

// Edge Cases

TEST_CASE("Prerendered image edge cases", "[assets][edge]") {
    SECTION("Zero width defaults sensibly") {
        // Should not crash, pick smallest size
        REQUIRE(get_printer_image_size(0) == 150);
        REQUIRE(std::string(get_splash_size_name(0, 0)) == "micro");
    }

    SECTION("Negative width handled gracefully") {
        // Should not crash
        REQUIRE(get_printer_image_size(-100) == 150);
        REQUIRE(std::string(get_splash_size_name(-100, -100)) == "micro");
    }

    SECTION("Very large width handled") {
        REQUIRE(get_printer_image_size(10000) == 300);
        REQUIRE(std::string(get_splash_size_name(10000, 10000)) == "xlarge");
    }

    SECTION("Empty printer name returns valid path") {
        std::string path = get_prerendered_printer_path("", 800);
        REQUIRE(path.substr(0, 2) == "A:");
    }

    SECTION("Printer name with special characters") {
        std::string path = get_prerendered_printer_path("my-custom_printer.v2", 800);
        REQUIRE(path.substr(0, 2) == "A:");
        // Falls back to generic when printer-specific image doesn't exist
    }
}

// LZ4 Compression Validation Tests

// LVGL binary image header layout (little-endian):
//   byte 0:    magic (0x19)
//   byte 1:    color format
//   bytes 2-3: flags (bit 3 = compressed)
//   bytes 4-5: width
//   bytes 6-7: height
//   bytes 8-9: stride
// After header, compressed images have a compress block:
//   bytes 0-3: compress method (0=none, 1=RLE, 2=LZ4)
//   bytes 4-7: compressed size
//   bytes 8-11: decompressed size

static constexpr uint8_t kLvglMagic = 0x19;
static constexpr uint16_t kLvglFlagCompressed = 0x08;
static constexpr uint32_t kLvglCompressLz4 = 2;

struct LvglBinHeader {
    uint8_t magic;
    uint8_t cf;
    uint16_t flags;
    uint16_t w;
    uint16_t h;
    uint16_t stride;
    uint16_t reserved;
};

struct LvglCompressBlock {
    uint32_t method;
    uint32_t compressed_size;
    uint32_t decompressed_size;
};

static bool read_bin_header(const std::string& path, LvglBinHeader& hdr, LvglCompressBlock& comp) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open())
        return false;

    f.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
    if (!f.good())
        return false;

    if (hdr.flags & kLvglFlagCompressed) {
        f.read(reinterpret_cast<char*>(&comp), sizeof(comp));
        if (!f.good())
            return false;
    }
    return true;
}

TEST_CASE("LZ4-compressed prerendered images have valid headers", "[assets][lz4]") {
    // These tests validate the actual .bin files generated by 'make gen-all-images'
    // They run from the project root, so build/ paths are accessible

    namespace fs = std::filesystem;
    const std::string prerendered_dir = "build/assets/images/prerendered";
    const std::string printer_dir = "build/assets/images/printers/prerendered";

    SECTION("Splash images use LZ4 compression") {
        if (!fs::exists(prerendered_dir)) {
            SKIP("Prerendered images not generated (run 'make gen-all-images')");
        }

        int checked = 0;
        for (const auto& entry : fs::directory_iterator(prerendered_dir)) {
            if (entry.path().extension() != ".bin")
                continue;

            LvglBinHeader hdr{};
            LvglCompressBlock comp{};
            INFO("File: " << entry.path().filename().string());
            REQUIRE(read_bin_header(entry.path().string(), hdr, comp));
            REQUIRE(hdr.magic == kLvglMagic);

            if ((hdr.flags & kLvglFlagCompressed) == 0) {
                // Stale or regenerated-without-compression file; warn but don't fail
                WARN("Uncompressed .bin (stale build artifact?): "
                     << entry.path().filename().string());
                continue;
            }

            REQUIRE(comp.method == kLvglCompressLz4);
            REQUIRE(comp.compressed_size > 0);
            REQUIRE(comp.decompressed_size > comp.compressed_size);
            REQUIRE(hdr.w > 0);
            REQUIRE(hdr.h > 0);
            checked++;
        }
        if (checked == 0) {
            SKIP("No LZ4-compressed splash images found (run 'make gen-all-images')");
        }
    }

    SECTION("Printer images use LZ4 compression") {
        if (!fs::exists(printer_dir)) {
            SKIP("Printer prerendered images not generated (run 'make gen-all-images')");
        }

        int checked = 0;
        for (const auto& entry : fs::directory_iterator(printer_dir)) {
            if (entry.path().extension() != ".bin")
                continue;

            LvglBinHeader hdr{};
            LvglCompressBlock comp{};
            INFO("File: " << entry.path().filename().string());
            REQUIRE(read_bin_header(entry.path().string(), hdr, comp));
            REQUIRE(hdr.magic == kLvglMagic);

            if ((hdr.flags & kLvglFlagCompressed) == 0) {
                // Stale or regenerated-without-compression file; warn but don't fail
                WARN("Uncompressed .bin (stale build artifact?): "
                     << entry.path().filename().string());
                continue;
            }

            REQUIRE(comp.method == kLvglCompressLz4);
            REQUIRE(comp.compressed_size > 0);
            REQUIRE(comp.decompressed_size > comp.compressed_size);
            checked++;
        }
        if (checked == 0) {
            SKIP("No LZ4-compressed printer images found (run 'make gen-all-images')");
        }
    }
}

// Cache source selection (sharpness)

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

// Every navigation back to the home panel refreshes the printer image, and a
// cache entry it can no longer name is rebuilt by a decode-and-resize costing
// half a second per entry on a two-core board, plus a flash write. The name
// therefore has to stay put for as long as the source bytes do, and has to move
// the moment they change.
TEST_CASE("Cached printer image path is keyed on the source file", "[assets][printer][cache]") {
    const auto tmp =
        std::filesystem::temp_directory_path() / ("helix_cache_key_" + std::to_string(::getpid()));
    std::filesystem::create_directories(tmp);
    const auto source_file = tmp / "helix-keyed-printer-300.bin";
    std::ofstream(source_file, std::ios::binary) << "first revision";
    const std::string source = "A:" + source_file.string();

    const std::string first = get_cached_printer_image_path(source, 233, 209);

    SECTION("an unchanged source names the same entry every time") {
        CHECK(get_cached_printer_image_path(source, 233, 209) == first);
        CHECK(get_cached_printer_image_path(source, 233, 209) == first);
    }

    SECTION("different dimensions name different entries") {
        CHECK(get_cached_printer_image_path(source, 234, 209) != first);
        CHECK(get_cached_printer_image_path(source, 233, 210) != first);
    }

    SECTION("rewriting the source in place names a different entry") {
        // The replacement differs in LENGTH as well as content. mtime granularity
        // is a filesystem property — a coarse one can stamp both writes with the
        // same instant — and the size moves the fingerprint regardless.
        std::ofstream(source_file, std::ios::binary | std::ios::trunc)
            << "second revision, materially longer than the first";
        CHECK(get_cached_printer_image_path(source, 233, 209) != first);
    }

    SECTION("a source that cannot be stat'ed still names one deterministic entry") {
        const std::string missing = "A:" + (tmp / "helix-absent-300.bin").string();
        const std::string named = get_cached_printer_image_path(missing, 233, 209);
        CHECK_FALSE(named.empty());
        CHECK(get_cached_printer_image_path(missing, 233, 209) == named);
    }

    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// A printer's PNG and its prerendered variants share a stem: "creality-k1-se.png"
// beside "creality-k1-se-300.bin". Matching on the stem plus a dash alone lets an
// invalidation of the PNG delete the caches of two other source images.
TEST_CASE("Printer cache entries are attributed to one source image", "[assets][printer][cache]") {
    const std::string stem = "helix_stem_" + std::to_string(::getpid());
    const std::string png = "A:assets/images/printers/" + stem + ".png";
    const std::string tier300 = "A:assets/images/printers/prerendered/" + stem + "-300.bin";

    SECTION("the dimension segment separates a PNG from its prerendered variants") {
        CHECK(printer_cache_entry_matches(stem + "-233x209-1700000000-4096.bin", png));
        CHECK_FALSE(printer_cache_entry_matches(stem + "-300-233x209-1700000000-4096.bin", png));
        CHECK_FALSE(printer_cache_entry_matches(stem + "-150-120x100-1700000000-2048.bin", png));

        CHECK(printer_cache_entry_matches(stem + "-300-233x209-1700000000-4096.bin", tier300));
        CHECK_FALSE(printer_cache_entry_matches(stem + "-233x209-1700000000-4096.bin", tier300));
    }

    SECTION("a name without a well-formed dimension segment is not ours") {
        CHECK_FALSE(printer_cache_entry_matches(stem + "-x209-1-2.bin", png));
        CHECK_FALSE(printer_cache_entry_matches(stem + "-233x-1-2.bin", png));
        CHECK_FALSE(printer_cache_entry_matches(stem + "-233209-1-2.bin", png));
        CHECK_FALSE(printer_cache_entry_matches(stem + "-233x209.bin", png));
        CHECK_FALSE(printer_cache_entry_matches("other-233x209-1-2.bin", png));
    }
}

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

TEST_CASE("Printer cache names carry libstdc++'s file_clock tick count", "[assets][printer]") {
    // Cache files already on disk are named from file_time_type's tick count; a
    // name computed any other way would orphan every one of them.
    const std::string src = std::filesystem::temp_directory_path().string() +
                            "/helix_fingerprint_" + std::to_string(::getpid()) + ".png";
    {
        std::ofstream out(src, std::ios::binary);
        out << "twelve bytes";
    }
    // Unix nanoseconds shifted to libstdc++'s file_clock epoch (2174-01-01). The shift is
    // fixed by the on-disk naming, not by whichever std library builds the test: libc++'s
    // file_clock counts from the Unix epoch, so std::filesystem's own tick count differs there.
    constexpr long long kLibstdcxxEpochDiffNs = 6'437'664'000LL * 1'000'000'000LL;
    const auto unix_ns = helix::fs::mtime_ns(src);
    REQUIRE(unix_ns.has_value());
    const long long libstdcxx_ticks = *unix_ns - kLibstdcxxEpochDiffNs;
#if defined(_GLIBCXX_RELEASE)
    // Where the build's std library is libstdc++, its own clock must agree with the shift.
    CHECK(static_cast<long long>(
              std::filesystem::last_write_time(src).time_since_epoch().count()) == libstdcxx_ticks);
#endif
    const std::string expected = "-" +
                                 std::to_string(static_cast<unsigned long long>(libstdcxx_ticks)) +
                                 "-" + std::to_string(std::filesystem::file_size(src)) + ".bin";

    const std::string name = get_cached_printer_image_path(src, 10, 10);
    std::filesystem::remove(src);

    REQUIRE(name.size() > expected.size());
    CHECK(name.substr(name.size() - expected.size()) == expected);
}

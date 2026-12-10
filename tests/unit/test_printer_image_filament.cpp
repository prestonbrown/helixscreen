// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "printer_image_filament.h"

#include "../catch_amalgamated.hpp"

using helix::PrinterImageFilamentPalette;

TEST_CASE_METHOD(HelixTestFixture,
                 "an empty spool silhouette disappears without repainting hardware",
                 "[printer_image][filament_image]") {
    PrinterImageFilamentPalette palette{};
    palette[2] = {0, true, true};
    const std::vector<uint8_t> original{20, 30, 40, 255};
    const std::vector<uint8_t> mask{0, 0, 3, 255};
    auto pixels = original;
    REQUIRE(helix::recolor_printer_image_filament(pixels, 1, 1, mask, 1, 1, palette));
    CHECK(pixels == original); // A loaded black spool keeps its flange.
    palette[2].present = false;
    REQUIRE(helix::recolor_printer_image_filament(pixels, 1, 1, mask, 1, 1, palette));
    CHECK(pixels == std::vector<uint8_t>{0, 0, 0, 0});
}

TEST_CASE_METHOD(HelixTestFixture, "filament artwork follows physical lane order and emptiness",
                 "[printer_image][filament_image]") {
    PrinterImageFilamentPalette palette{{{0x0acc38, true, true},
                                         {0x161616, true, true},
                                         {0xffffff, false, true},
                                         {0x0acc38, true, true}}};
    std::vector<uint8_t> pixels(5 * 4, 255);
    const std::vector<uint8_t> mask{1, 255, 0, 255, 2, 255, 0, 255, 3, 255,
                                    0, 255, 4, 128, 0, 255, 0, 255, 0, 255};
    REQUIRE(helix::recolor_printer_image_filament(pixels, 5, 1, mask, 5, 1, palette));
    CHECK(std::vector<uint8_t>(pixels.begin(), pixels.begin() + 8) ==
          std::vector<uint8_t>{10, 204, 56, 255, 22, 22, 22, 255});
    CHECK(pixels[11] == 0); // Empty bottom-rear lane has no visible winding.
    CHECK(pixels[8] == 0);
    CHECK(pixels[9] == 0);
    CHECK(pixels[10] == 0);
    CHECK(std::vector<uint8_t>(pixels.begin() + 12, pixels.begin() + 16) ==
          std::vector<uint8_t>{5, 102, 28, 255});
    CHECK(std::vector<uint8_t>(pixels.begin() + 16, pixels.end()) ==
          std::vector<uint8_t>{255, 255, 255, 255}); // Hardware is untouched.
}

TEST_CASE_METHOD(HelixTestFixture, "unknown filament metadata preserves original pixels",
                 "[printer_image][filament_image]") {
    const std::vector<uint8_t> original{34, 56, 78, 91};
    auto pixels = original;
    const std::vector<uint8_t> mask{1, 255, 0, 255};
    REQUIRE(helix::recolor_printer_image_filament(pixels, 1, 1, mask, 1, 1, {}));
    CHECK(pixels == original);
    CHECK(helix::printer_image_filament_key({}).empty());
}

TEST_CASE_METHOD(HelixTestFixture, "malformed filament masks never partly repaint an image",
                 "[printer_image][filament_image]") {
    const std::vector<uint8_t> original{10, 20, 30, 40, 50, 60, 70, 80};
    auto pixels = original;
    PrinterImageFilamentPalette palette{};
    palette[0] = {0xff0000, true, true};
    const std::vector<uint8_t> invalid{1, 255, 0, 255, 5, 255, 0, 255};
    CHECK_FALSE(helix::recolor_printer_image_filament(pixels, 2, 1, invalid, 2, 1, palette));
    CHECK(pixels == original);
    CHECK_FALSE(helix::recolor_printer_image_filament(pixels, 2, 1, {1, 255}, 2, 1, palette));
    CHECK(pixels == original);
    CHECK_FALSE(helix::recolor_printer_image_filament(pixels, -2, 1, invalid, 2, 1, palette));
}

TEST_CASE_METHOD(HelixTestFixture, "filament palette cache keys distinguish black from empty",
                 "[printer_image][filament_image]") {
    PrinterImageFilamentPalette palette{};
    palette[2] = {0, true, true};
    const auto loaded_black = helix::printer_image_filament_key(palette);
    palette[2].present = false;
    const auto empty = helix::printer_image_filament_key(palette);
    CHECK(empty != loaded_black);
    palette[2].color = 0xff0000;
    CHECK(helix::printer_image_filament_key(palette) == empty);
    palette[2].present = true;
    CHECK(helix::printer_image_filament_key(palette) != loaded_black);
}

TEST_CASE_METHOD(HelixTestFixture, "filament mask art is opt-in and custom pictures stay unchanged",
                 "[printer_image][filament_image]") {
    CHECK_FALSE(
        helix::printer_image_filament_mask("A:assets/images/printers/flashforge-adventurer-5x.png")
            .empty());
    CHECK_FALSE(helix::printer_image_filament_mask(
                    "A:assets/images/printers/prerendered/flashforge-adventurer-5x-300.bin")
                    .empty());
    CHECK(helix::printer_image_filament_mask("A:config/custom_images/flashforge-adventurer-5x.bin")
              .empty());
    CHECK(
        helix::printer_image_filament_mask("A:assets/images/printers/generic-corexy.png").empty());
}

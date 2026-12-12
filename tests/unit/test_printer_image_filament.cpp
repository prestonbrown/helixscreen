// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "printer_image_filament.h"
#include "printer_image_filament_palette.h"

#include "../catch_amalgamated.hpp"

using helix::PrinterImageFilamentPalette;

TEST_CASE_METHOD(HelixTestFixture, "slot snapshots map global indices and preserve unknown colors",
                 "[printer_image][filament_image]") {
    helix::AmsSystemInfo info;
    helix::AmsUnit unit;
    helix::SlotInfo slot;
    slot.global_index = 2;
    slot.status = helix::SlotStatus::AVAILABLE;
    unit.slots.push_back(slot);
    info.units.push_back(unit);
    CHECK(helix::printer_image_filament_palette(nullptr) == PrinterImageFilamentPalette{});
    CHECK(helix::printer_image_filament_palette(&info) == PrinterImageFilamentPalette{});

    SECTION("global index rather than vector order selects the mask lane") {
        info.units[0].slots[0].color_rgb = 0xff0000;
        const auto palette = helix::printer_image_filament_palette(&info);
        CHECK(palette[2].known);
        CHECK(palette[2].present);
        CHECK(palette[2].color == 0xff0000);
        CHECK_FALSE(palette[0].known);
    }
    SECTION("explicit material makes the default gray a known color") {
        info.units[0].slots[0].material = "PLA";
        CHECK(helix::printer_image_filament_palette(&info)[2].known);
    }
    SECTION("empty does not require filament metadata") {
        info.units[0].slots[0].status = helix::SlotStatus::EMPTY;
        const auto palette = helix::printer_image_filament_palette(&info);
        CHECK(palette[2].known);
        CHECK_FALSE(palette[2].present);
    }
    SECTION("absent units and unknown status do not reuse remembered colors") {
        info.units[0].slots[0].color_rgb = 0xff0000;
        info.units[0].absent = true;
        CHECK(helix::printer_image_filament_palette(&info) == PrinterImageFilamentPalette{});
        info.units[0].absent = false;
        info.units[0].slots[0].status = helix::SlotStatus::UNKNOWN;
        CHECK(helix::printer_image_filament_palette(&info) == PrinterImageFilamentPalette{});
    }
    SECTION("a second unit's slots reach the palette up to the label limit") {
        info.units[0].slots[0].color_rgb = 0xff0000;
        info.units[0].slots[0].global_index = 15;
        const auto palette = helix::printer_image_filament_palette(&info);
        CHECK(palette.size() == 16);
        CHECK(palette[15].color == 0xff0000);
    }
    SECTION("indices no mask can label cannot repaint a lane") {
        info.units[0].slots[0].color_rgb = 0xff0000;
        for (int index : {-1, 16, 100}) {
            info.units[0].slots[0].global_index = index;
            CHECK(helix::printer_image_filament_palette(&info) == PrinterImageFilamentPalette{});
        }
    }
}

TEST_CASE_METHOD(HelixTestFixture, "tier masks sample labels without a full-resolution copy",
                 "[printer_image][filament_image]") {
    PrinterImageFilamentPalette palette{};
    palette.set(0, {0xffffff, true, true});
    std::vector<uint8_t> pixels(741 * 800 * 4, 255);
    std::vector<uint8_t> mask(278 * 300 * 4, 0);
    for (size_t i = 0; i < mask.size(); i += 4) {
        mask[i] = 1;
        mask[i + 1] = 190;
        mask[i + 3] = 255;
    }
    REQUIRE(helix::recolor_printer_image_filament(pixels, 741, 800, mask.data(), mask.size(), 278,
                                                  300, palette));
    CHECK(pixels[0] == 190);
    CHECK(pixels[pixels.size() - 2] == 190);
    CHECK_FALSE(helix::recolor_printer_image_filament(pixels, 741, 800, nullptr, mask.size(), 278,
                                                      300, palette));
}

TEST_CASE_METHOD(HelixTestFixture,
                 "an empty spool silhouette disappears without repainting hardware",
                 "[printer_image][filament_image]") {
    PrinterImageFilamentPalette palette{};
    palette.set(2, {0, true, true});
    const std::vector<uint8_t> original{20, 30, 40, 255};
    const std::vector<uint8_t> mask{0, 0, 3, 255};
    auto pixels = original;
    REQUIRE(helix::recolor_printer_image_filament(pixels, 1, 1, mask, 1, 1, palette));
    CHECK(pixels == original); // A loaded black spool keeps its flange.
    palette.set(2, {0, false, true});
    REQUIRE(helix::recolor_printer_image_filament(pixels, 1, 1, mask, 1, 1, palette));
    CHECK(pixels == std::vector<uint8_t>{0, 0, 0, 0});
}

TEST_CASE_METHOD(HelixTestFixture, "filament artwork follows physical lane order and emptiness",
                 "[printer_image][filament_image]") {
    PrinterImageFilamentPalette palette{{0x0acc38, true, true},
                                        {0x161616, true, true},
                                        {0xffffff, false, true},
                                        {0x0acc38, true, true}};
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
    palette.set(0, {0xff0000, true, true});
    const std::vector<uint8_t> invalid{1, 255, 0, 255, 17, 255, 0, 255};
    CHECK_FALSE(helix::recolor_printer_image_filament(pixels, 2, 1, invalid, 2, 1, palette));
    CHECK(pixels == original);
    CHECK_FALSE(helix::recolor_printer_image_filament(pixels, 2, 1, {1, 255}, 2, 1, palette));
    CHECK(pixels == original);
    CHECK_FALSE(helix::recolor_printer_image_filament(pixels, -2, 1, invalid, 2, 1, palette));
}

TEST_CASE_METHOD(HelixTestFixture, "filament palette cache keys distinguish black from empty",
                 "[printer_image][filament_image]") {
    PrinterImageFilamentPalette palette{};
    palette.set(2, {0, true, true});
    const auto loaded_black = helix::printer_image_filament_key(palette);
    palette.set(2, {0, false, true});
    const auto empty = helix::printer_image_filament_key(palette);
    CHECK(empty != loaded_black);
    palette.set(2, {0xff0000, false, true});
    CHECK(helix::printer_image_filament_key(palette) == empty);
    palette.set(2, {0xff0000, true, true});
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

TEST_CASE_METHOD(HelixTestFixture, "masks label any slot up to the palette limit",
                 "[printer_image][filament_image]") {
    PrinterImageFilamentPalette palette{};
    palette.set(5, {0xff0000, true, true});
    const std::vector<uint8_t> original{10, 20, 30, 255, 40, 50, 60, 255};

    SECTION("a sixth lane takes its slot's color") {
        auto pixels = original;
        REQUIRE(helix::recolor_printer_image_filament(
            pixels, 2, 1, {6, 255, 0, 255, 2, 255, 0, 255}, 2, 1, palette));
        CHECK(std::vector<uint8_t>(pixels.begin(), pixels.begin() + 4) ==
              std::vector<uint8_t>{255, 0, 0, 255});
        // Lane 2 lies past nothing known in this palette: its pixels stay.
        CHECK(std::vector<uint8_t>(pixels.begin() + 4, pixels.end()) ==
              std::vector<uint8_t>{40, 50, 60, 255});
    }
    SECTION("a label past the palette keeps its pixels") {
        auto pixels = original;
        const std::vector<uint8_t> mask{16, 255, 16, 255, 7, 255, 0, 255};
        REQUIRE(helix::recolor_printer_image_filament(pixels, 2, 1, mask, 2, 1, palette));
        CHECK(pixels == original);
    }
    SECTION("a label no palette can hold rejects the mask") {
        auto pixels = original;
        CHECK_FALSE(helix::recolor_printer_image_filament(
            pixels, 2, 1, {17, 255, 0, 255, 6, 255, 0, 255}, 2, 1, palette));
        CHECK_FALSE(helix::recolor_printer_image_filament(
            pixels, 2, 1, {6, 255, 17, 255, 6, 255, 0, 255}, 2, 1, palette));
        CHECK(pixels == original);
    }
}

TEST_CASE_METHOD(HelixTestFixture, "palettes that show the same art compare and key alike",
                 "[printer_image][filament_image]") {
    PrinterImageFilamentPalette four{};
    four.set(0, {0x00ff00, true, true});
    PrinterImageFilamentPalette grown = four;
    grown.set(9, {0xff0000, true, true});
    CHECK(grown != four);
    CHECK(helix::printer_image_filament_key(grown) != helix::printer_image_filament_key(four));
    grown.set(9, {});
    CHECK(grown == four);
    CHECK(grown.size() == 1);
    CHECK(helix::printer_image_filament_key(grown) == helix::printer_image_filament_key(four));
    CHECK_FALSE(grown.set(PrinterImageFilamentPalette::kMaxSlots, {0xff0000, true, true}));
    CHECK(grown == four);
}

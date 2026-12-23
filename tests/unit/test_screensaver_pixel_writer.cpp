// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/sample_checks.h"
#include "screensaver_fast_math.h"
#include "screensaver_pixel_writer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::FrameTarget;
using helix::ui::PixelFormat;
using helix::ui::PixelWriter;
using helix::ui::Rgb;

namespace {

constexpr uint8_t kUntouched = 0xAA;

/// A heap frame whose every byte starts as kUntouched, so a write outside its pixel shows.
struct TestFrame {
    std::vector<uint8_t> bytes;
    FrameTarget target;

    TestFrame(uint32_t w, uint32_t h, uint32_t stride, PixelFormat format)
        : bytes(static_cast<size_t>(stride) * h, kUntouched) {
        target = {bytes.data(), stride, w, h, format};
    }
    TestFrame(const TestFrame&) = delete;
    TestFrame& operator=(const TestFrame&) = delete;
};

} // namespace

TEST_CASE("PixelWriter stores a colour in either format and leaves the other bytes alone",
          "[screensaver][pixel_writer]") {
    struct Row {
        const char* name;
        PixelFormat format;
        Rgb colour;
        std::vector<uint8_t> stored;
        Rgb read_back;
    };
    constexpr auto kXrgb = PixelFormat::XRGB8888;
    constexpr auto k565 = PixelFormat::RGB565;
    const Row rows[] = {
        // B, G, R and an opaque X byte.
        {"xrgb", kXrgb, {0x12, 0x34, 0x56}, {0x56, 0x34, 0x12, 0xFF}, {0x12, 0x34, 0x56}},
        // The top 5, 6 and 5 bits, little-endian; levels widen back by repeating their top bits.
        {"565 mixed", k565, {0x12, 0x34, 0x56}, {0xAA, 0x11}, {16, 52, 82}},
        {"565 red", k565, {255, 0, 0}, {0x00, 0xF8}, {255, 0, 0}},
        {"565 green", k565, {0, 255, 0}, {0xE0, 0x07}, {0, 255, 0}},
        {"565 blue", k565, {0, 0, 255}, {0x1F, 0x00}, {0, 0, 255}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        TestFrame frame(4, 3, 4 * 4 + 8, row.format);
        PixelWriter writer(frame.target);
        writer.put(2, 1, row.colour);

        std::vector<uint8_t> expected(frame.bytes.size(), kUntouched);
        std::copy(row.stored.begin(), row.stored.end(),
                  expected.begin() + frame.target.stride + 2 * row.stored.size());
        CHECK(frame.bytes == expected);
        CHECK(writer.get(2, 1) == row.read_back);
    }

    CHECK(PixelWriter::unpack565(0x0000) == Rgb{0, 0, 0});
    CHECK(PixelWriter::unpack565(0xFFFF) == Rgb{255, 255, 255});
    // r5 = 0b10000 widens to 0b10000100, g6 = 0b100000 to 0b10000010, b5 like r5.
    CHECK(PixelWriter::unpack565(0x8000) == Rgb{132, 0, 0});
    CHECK(PixelWriter::unpack565(0x0400) == Rgb{0, 130, 0});
    CHECK(PixelWriter::unpack565(0x0010) == Rgb{0, 0, 132});

    // fill() covers every pixel and no row padding.
    TestFrame filled(5, 4, 5 * 4 + 12, kXrgb);
    PixelWriter(filled.target).fill(Rgb{1, 2, 3});
    std::vector<uint8_t> expected(filled.bytes.size(), kUntouched);
    for (size_t y = 0; y < 4; y++) {
        for (size_t x = 0; x < 5; x++) {
            const uint8_t px[] = {3, 2, 1, 0xFF};
            std::copy(px, px + 4, expected.begin() + y * filled.target.stride + x * 4);
        }
    }
    CHECK(filled.bytes == expected);
}

TEST_CASE("PixelWriter dithers RGB565 with a 4x4 ordered pattern and writes XRGB8888 exactly",
          "[screensaver][pixel_writer]") {
    TestFrame frame(4, 4, 8, PixelFormat::RGB565);
    PixelWriter writer(frame.target);
    for (int32_t y = 0; y < 4; y++) {
        for (int32_t x = 0; x < 4; x++) {
            writer.put_dithered(x, y, Rgb{70, 70, 70});
        }
    }

    // 70 is 8.51 red and blue levels of 31: half the cells round up, in a checkerboard.
    constexpr uint8_t kRedBlue[4][4] = {{8, 9, 8, 9}, {9, 8, 9, 8}, {8, 9, 8, 9}, {9, 8, 9, 8}};
    // 70 is 17.29 green levels of 63: the five cells with the highest thresholds round up.
    int green_up = 0;
    for (int32_t y = 0; y < 4; y++) {
        for (int32_t x = 0; x < 4; x++) {
            CAPTURE(x, y);
            const size_t at = static_cast<size_t>(y) * 8 + static_cast<size_t>(x) * 2;
            const uint16_t v = static_cast<uint16_t>(frame.bytes[at] | frame.bytes[at + 1] << 8);
            CHECK((v >> 11) == kRedBlue[y][x]);
            CHECK((v & 0x1F) == kRedBlue[y][x]);
            const int green = (v >> 5) & 0x3F;
            CHECK((green == 17 || green == 18));
            green_up += green == 18 ? 1 : 0;
        }
    }
    CHECK(green_up == 5);

    // The ends of the range never dither.
    for (uint8_t t = 0; t < 16; t++) {
        CAPTURE(static_cast<int>(t));
        CHECK(helix::ui::dither_channel(0, 31, t) == 0);
        CHECK(helix::ui::dither_channel(255, 31, t) == 31);
        CHECK(helix::ui::dither_channel(255, 63, t) == 63);
    }

    TestFrame exact(1, 1, 4, PixelFormat::XRGB8888);
    PixelWriter(exact.target).put_dithered(0, 0, Rgb{70, 71, 72});
    CHECK(PixelWriter(exact.target).get(0, 0) == Rgb{70, 71, 72});
}

TEST_CASE("fill_rect fills the part of a box inside the frame and nothing else",
          "[screensaver][pixel_writer]") {
    using helix::ui::DirtyRect;
    for (const PixelFormat format : {PixelFormat::XRGB8888, PixelFormat::RGB565}) {
        for (const DirtyRect box :
             {DirtyRect{2, 1, 5, 3}, DirtyRect{-3, -2, 1, 9}, DirtyRect{6, 5, 12, 12},
              DirtyRect{9, 9, 12, 12}, DirtyRect{}}) {
            TestFrame got(8, 7, 8 * 4 + 4, format);
            TestFrame hand(8, 7, 8 * 4 + 4, format);
            TestFrame dithered(8, 7, 8 * 4 + 4, format);
            TestFrame hand_dithered(8, 7, 8 * 4 + 4, format);
            const Rgb c{123, 45, 210};
            PixelWriter(got.target).fill_rect(box, c);
            PixelWriter(dithered.target).fill_rect_dithered(box, c);
            PixelWriter wh(hand.target);
            PixelWriter whd(hand_dithered.target);
            for (int32_t y = box.y1; y <= box.y2; y++) {
                for (int32_t x = box.x1; x <= box.x2; x++) {
                    if (wh.contains(x, y)) {
                        wh.put(x, y, c);
                        whd.put_dithered(x, y, c);
                    }
                }
            }
            CHECK(got.bytes == hand.bytes);
            CHECK(dithered.bytes == hand_dithered.bytes);
        }
    }
}

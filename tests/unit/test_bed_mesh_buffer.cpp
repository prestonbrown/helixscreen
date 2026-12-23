// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/sample_checks.h"
#include "bed_mesh_buffer.h"

#include "../catch_amalgamated.hpp"

using namespace helix::mesh;

TEST_CASE("PixelBuffer: clear fills all pixels", "[bed_mesh]") {
    PixelBuffer buf(3, 2);
    buf.clear(255, 128, 64, 200);

    // Check every pixel has BGRA order
    for (int y = 0; y < 2; y++) {
        for (int x = 0; x < 3; x++) {
            const uint8_t* p = buf.pixel_at(x, y);
            REQUIRE(p != nullptr);
            CHECK(p[0] == 64);  // B
            CHECK(p[1] == 128); // G
            CHECK(p[2] == 255); // R
            CHECK(p[3] == 200); // A
        }
    }
}

TEST_CASE("PixelBuffer: out-of-bounds set_pixel is no-op", "[bed_mesh]") {
    PixelBuffer buf(5, 5);
    buf.clear(0, 0, 0, 0);

    // These should not crash or modify anything
    buf.set_pixel(-1, 0, 255, 255, 255, 255);
    buf.set_pixel(0, -1, 255, 255, 255, 255);
    buf.set_pixel(5, 0, 255, 255, 255, 255);
    buf.set_pixel(0, 5, 255, 255, 255, 255);
    buf.set_pixel(-100, -100, 255, 255, 255, 255);
    buf.set_pixel(1000, 1000, 255, 255, 255, 255);

    // Verify buffer is still all zeros
    for (int y = 0; y < 5; y++) {
        for (int x = 0; x < 5; x++) {
            const uint8_t* p = buf.pixel_at(x, y);
            CHECK(p[0] == 0);
            CHECK(p[1] == 0);
            CHECK(p[2] == 0);
            CHECK(p[3] == 0);
        }
    }
}

TEST_CASE("PixelBuffer: operations on zero-size buffer", "[bed_mesh]") {
    PixelBuffer buf(0, 0);
    // None of these should crash
    buf.clear(255, 255, 255, 255);
    buf.set_pixel(0, 0, 255, 0, 0, 255);
    buf.fill_hline(0, 10, 0, 255, 0, 0, 255);
    buf.draw_line(0, 0, 5, 5, 255, 0, 0, 255);
    CHECK(buf.pixel_at(0, 0) == nullptr);
}

TEST_CASE("PixelBuffer: alpha blend mid-value accuracy", "[bed_mesh]") {
    PixelBuffer buf(1, 1);
    // Background: R=0, G=0, B=0, A=255
    buf.clear(0, 0, 0, 255);

    // Blend with alpha=128: result = (200 * 128 + 0 * 127) / 255 = ~100
    buf.set_pixel(0, 0, 200, 100, 50, 128);

    const uint8_t* p = buf.pixel_at(0, 0);
    // (200 * 128) / 255 = ~100
    CHECK(p[2] >= 99);
    CHECK(p[2] <= 101);
    // (100 * 128) / 255 = ~50
    CHECK(p[1] >= 49);
    CHECK(p[1] <= 51);
    // (50 * 128) / 255 = ~25
    CHECK(p[0] >= 24);
    CHECK(p[0] <= 26);
}

TEST_CASE("PixelBuffer: draw_line with thickness", "[bed_mesh]") {
    PixelBuffer buf(20, 20);
    buf.clear(0, 0, 0, 0);

    // Horizontal line with thickness 3 at y=10
    buf.draw_line(2, 10, 15, 10, 255, 0, 0, 255, 3);

    // Center line
    CHECK(buf.pixel_at(8, 10)[2] == 255);
    // One pixel above and below should also be drawn
    CHECK(buf.pixel_at(8, 9)[2] == 255);
    CHECK(buf.pixel_at(8, 11)[2] == 255);
    // Two pixels away should not
    CHECK(buf.pixel_at(8, 8)[2] == 0);
    CHECK(buf.pixel_at(8, 12)[2] == 0);
}

TEST_CASE("PixelBuffer: draw_line clipped to bounds", "[bed_mesh]") {
    PixelBuffer buf(10, 10);
    buf.clear(0, 0, 0, 0);

    // Line that extends well outside bounds -- should not crash
    buf.draw_line(-50, -50, 50, 50, 255, 0, 0, 255);

    // Some pixel on the diagonal within bounds should be set
    CHECK(buf.pixel_at(5, 5)[2] == 255);
}

TEST_CASE("BedMeshBuffer solid triangle fill", "[bed_mesh]") {
    SECTION("fills the interior and nothing outside it") {
        PixelBuffer buf(30, 30);
        buf.clear(0, 0, 0, 0);

        buf.fill_triangle_solid(15, 5, 5, 25, 25, 25, 255, 0, 0, 255);

        const uint8_t* p = buf.pixel_at(15, 18); // centroid
        REQUIRE(p != nullptr);
        CHECK(p[2] == 255);                    // R
        CHECK(p[1] == 0);                      // G
        CHECK(p[0] == 0);                      // B
        CHECK(p[3] == 255);                    // A
        CHECK(buf.pixel_at(15, 25)[2] == 255); // bottom edge

        CHECK(buf.pixel_at(0, 0)[2] == 0);
        CHECK(buf.pixel_at(29, 0)[2] == 0);
        CHECK(buf.pixel_at(0, 29)[2] == 0);
        CHECK(buf.pixel_at(29, 29)[2] == 0);
        CHECK(buf.pixel_at(15, 3)[2] == 0); // just above the apex
    }

    SECTION("degenerate triangle (collinear points) does not crash") {
        PixelBuffer buf(20, 20);
        buf.clear(0, 0, 0, 0);

        // All on same line -- horizontal
        buf.fill_triangle_solid(0, 10, 10, 10, 20, 10, 255, 0, 0, 255);
        // All on same line -- vertical
        buf.fill_triangle_solid(10, 0, 10, 10, 10, 20, 255, 0, 0, 255);
        // All same point
        buf.fill_triangle_solid(5, 5, 5, 5, 5, 5, 255, 0, 0, 255);
    }

    SECTION("triangle fully off-screen does not crash") {
        PixelBuffer buf(20, 20);
        buf.clear(0, 0, 0, 0);

        // Entirely above
        buf.fill_triangle_solid(5, -30, 0, -20, 10, -20, 255, 0, 0, 255);
        // Entirely below
        buf.fill_triangle_solid(5, 50, 0, 40, 10, 40, 255, 0, 0, 255);
        // Entirely to the right
        buf.fill_triangle_solid(100, 5, 90, 15, 110, 15, 255, 0, 0, 255);

        // Buffer should still be all zeros
        helix::test::SampleChecks samples;
        for (int y = 0; y < 20; y++) {
            for (int x = 0; x < 20; x++) {
                SAMPLE_CHECK(samples, buf.pixel_at(x, y)[2] == 0, y * 100 + x);
            }
        }
        samples.done(20 * 20);
    }

    SECTION("partially off-screen clips correctly") {
        PixelBuffer buf(20, 20);
        buf.clear(0, 0, 0, 0);

        // Triangle with apex above the buffer
        buf.fill_triangle_solid(10, -10, 0, 15, 19, 15, 255, 0, 0, 255);

        CHECK(buf.pixel_at(10, 10)[2] == 255);
    }

    SECTION("vertex order does not matter") {
        PixelBuffer buf1(30, 30);
        PixelBuffer buf2(30, 30);
        buf1.clear(0, 0, 0, 0);
        buf2.clear(0, 0, 0, 0);

        // Same triangle, different vertex order
        buf1.fill_triangle_solid(15, 5, 5, 25, 25, 25, 255, 0, 0, 255);
        buf2.fill_triangle_solid(25, 25, 15, 5, 5, 25, 255, 0, 0, 255);

        // Both should produce identical output
        helix::test::SampleChecks samples;
        for (int y = 0; y < 30; y++) {
            for (int x = 0; x < 30; x++) {
                SAMPLE_CHECK(samples, buf1.pixel_at(x, y)[2] == buf2.pixel_at(x, y)[2],
                             y * 100 + x);
            }
        }
        samples.done(30 * 30);
    }
}

TEST_CASE("BedMeshBuffer gradient triangle fill", "[bed_mesh]") {
    SECTION("produces color interpolation near vertices") {
        PixelBuffer buf(100, 100);
        buf.clear(0, 0, 0, 0);

        // Red at top, green at bottom-left, blue at bottom-right
        buf.fill_triangle_gradient(50, 5, 255, 0, 0,  // v1: red
                                   5, 90, 0, 255, 0,  // v2: green
                                   95, 90, 0, 0, 255, // v3: blue
                                   255);

        // Near the red vertex (50, 8) -- should be mostly red
        const uint8_t* p_red = buf.pixel_at(50, 8);
        REQUIRE(p_red != nullptr);
        CHECK(p_red[2] > 150); // R channel dominant
        CHECK(p_red[1] < 80);  // G channel low
        CHECK(p_red[0] < 80);  // B channel low

        // Near the green vertex (10, 85) -- should be mostly green
        const uint8_t* p_green = buf.pixel_at(10, 85);
        REQUIRE(p_green != nullptr);
        CHECK(p_green[1] > 150); // G channel dominant
        CHECK(p_green[2] < 100); // R channel lower

        // Near the blue vertex (90, 85) -- should be mostly blue
        const uint8_t* p_blue = buf.pixel_at(90, 85);
        REQUIRE(p_blue != nullptr);
        CHECK(p_blue[0] > 150); // B channel dominant
        CHECK(p_blue[2] < 100); // R channel lower
    }

    SECTION("degenerate case does not crash") {
        PixelBuffer buf(20, 20);
        buf.clear(0, 0, 0, 0);

        // Collinear points
        buf.fill_triangle_gradient(0, 10, 255, 0, 0, 10, 10, 0, 255, 0, 20, 10, 0, 0, 255, 255);
        // Zero-area (all same point)
        buf.fill_triangle_gradient(5, 5, 255, 0, 0, 5, 5, 0, 255, 0, 5, 5, 0, 0, 255, 255);
    }
}

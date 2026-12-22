// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_select_panel_test_access.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "app_globals.h"
#include "print_history_data.h"
#include "printer_state.h"
#include "screensaver_fast_math.h"
#include "screensaver_maze.h"
#include "screensaver_maze_sim.h"
#include "screensaver_pixel_writer.h"
#include "thumbnail_cache.h"
#include "thumbnail_rules.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::DirtyRect;
using helix::ui::FrameTarget;
using helix::ui::MazeArt;
using helix::ui::MazeItem;
using helix::ui::MazeItemKind;
using helix::ui::MazeMap;
using helix::ui::MazePose;
using helix::ui::MazeRenderer;
using helix::ui::MazeScreensaver;
using helix::ui::MazeSim;
using helix::ui::MazeTile;
using helix::ui::MazeWalker;
using helix::ui::PixelFormat;
using helix::ui::WalkEvent;

namespace {

using helix::test::TestFrame;

/// Cells reachable from cell (0, 0) through open passages.
int reachable_cells(const MazeMap& map) {
    const int n = map.cells();
    std::vector<bool> seen(static_cast<size_t>(n * n), false);
    std::deque<int> todo{0};
    seen[0] = true;
    int count = 0;
    while (!todo.empty()) {
        const int c = todo.front();
        todo.pop_front();
        count++;
        for (int d = 0; d < 4; d++) {
            if (!map.passage(c % n, c / n, d)) {
                continue;
            }
            const int nx = c % n + helix::ui::kHeadingDx[d];
            const int ny = c / n + helix::ui::kHeadingDy[d];
            const int next = ny * n + nx;
            if (!seen[static_cast<size_t>(next)]) {
                seen[static_cast<size_t>(next)] = true;
                todo.push_back(next);
            }
        }
    }
    return count;
}

/// Open passages between cells, each counted once.
int open_edges(const MazeMap& map) {
    int edges = 0;
    for (int cy = 0; cy < map.cells(); cy++) {
        for (int cx = 0; cx < map.cells(); cx++) {
            edges += map.passage(cx, cy, 0) ? 1 : 0;
            edges += map.passage(cx, cy, 1) ? 1 : 0;
        }
    }
    return edges;
}

/// Open passages out of cell (cx, cy).
int passages(const MazeMap& map, int cx, int cy) {
    int count = 0;
    for (int d = 0; d < 4; d++) {
        count += map.passage(cx, cy, d) ? 1 : 0;
    }
    return count;
}

/// A w x h image of one colour.
helix::ui::MazeImage solid(int w, int h, uint32_t argb) {
    helix::ui::MazeImage img;
    img.w = w;
    img.h = h;
    img.argb.assign(static_cast<size_t>(w * h), argb);
    return img;
}

/// room(15) with a 7 x 7 brick island in its middle (tiles 4..10): cells 2..4 square are
/// inside it, and the ring of cells round it circles it.
MazeMap island_room() {
    const int size = 15;
    std::vector<MazeTile> tiles(static_cast<size_t>(size * size), MazeTile::BRICK);
    for (int y = 1; y < size - 1; y++) {
        for (int x = 1; x < size - 1; x++) {
            const bool island = x >= 4 && x <= 10 && y >= 4 && y <= 10;
            tiles[static_cast<size_t>(y * size + x)] = island ? MazeTile::BRICK : MazeTile::OPEN;
        }
    }
    MazeMap map;
    map.set_tiles(size, tiles);
    return map;
}

/// Advances in 50 ms steps until the walker stops or passes `limit` moves.
void walk_to_stop(MazeWalker& walker, const MazeMap& map, uint32_t limit) {
    while (!walker.stopped() && walker.moves() <= limit) {
        WalkEvent event = WalkEvent::NONE;
        walker.advance(map, 50, event);
    }
}

/// A started scene's map with its start and exit cells, as cy * cells + cx.
struct OpenedMaze {
    MazeSim sim;
    int start = -1;
    int exit = -1;

    explicit OpenedMaze(uint32_t seed) {
        std::minstd_rand rng(seed);
        TestFrame frame(8, 8, PixelFormat::XRGB8888);
        sim.init(frame.target, rng, 4, MazeArt{});
        const int n = sim.map().cells();
        start = sim.walker().cell_y() * n + sim.walker().cell_x();
        for (const MazeItem& item : sim.items()) {
            if (item.kind == MazeItemKind::EXIT) {
                exit = static_cast<int>(item.y) / 2 * n + static_cast<int>(item.x) / 2;
            }
        }
    }
};

/// Every tile of the outer ring is a wall.
void check_closed_outside(const MazeMap& map) {
    for (int i = 0; i < map.size(); i++) {
        CHECK(map.wall(i, 0));
        CHECK(map.wall(i, map.size() - 1));
        CHECK(map.wall(0, i));
        CHECK(map.wall(map.size() - 1, i));
    }
}

/// A corridor running east: open tiles (1..size-2, mid), brick elsewhere.
MazeMap corridor(int size) {
    std::vector<MazeTile> tiles(static_cast<size_t>(size * size), MazeTile::BRICK);
    const int mid = size / 2;
    for (int x = 1; x < size - 1; x++) {
        tiles[static_cast<size_t>(mid * size + x)] = MazeTile::OPEN;
    }
    MazeMap map;
    map.set_tiles(size, tiles);
    return map;
}

} // namespace

TEST_CASE("every maze is closed and whole: perfect as generated, with loops, rooms and placed "
          "items once opened",
          "[screensaver][maze]") {
    helix::test::SampleChecks samples;
    const int cells = MazeSim::CELLS * MazeSim::CELLS;
    int extra_total = 0;
    for (uint32_t seed = 1; seed <= 200; seed++) {
        INFO("seed " << seed);
        if (seed <= 50) {
            std::minstd_rand rng(seed);
            MazeMap map;
            map.generate(MazeSim::CELLS, rng);
            REQUIRE(map.size() == 2 * MazeSim::CELLS + 1);
            // Perfect: every cell reachable through exactly cells - 1 passages.
            CHECK(reachable_cells(map) == cells);
            CHECK(open_edges(map) == cells - 1);
            check_closed_outside(map);
            // Pictures hang only on walls, indices 0..15 once each; every wall
            // reaches the outside.
            std::vector<int> seen(MazeMap::kPictureWalls, 0);
            for (int y = 0; y < map.size(); y++) {
                for (int x = 0; x < map.size(); x++) {
                    INFO("cell " << x << "," << y);
                    if (map.wall(x, y)) {
                        SAMPLE_REQUIRE(samples, map.boundary_wall(x, y), seed);
                    }
                    if (map.tile(x, y) == MazeTile::PICTURE) {
                        SAMPLE_CHECK(samples, map.wall(x, y), seed);
                        const int i = map.picture_index(x, y);
                        SAMPLE_REQUIRE(samples, i < MazeMap::kPictureWalls, seed);
                        seen[static_cast<size_t>(i)]++;
                    } else {
                        SAMPLE_CHECK(samples, map.picture_index(x, y) == 0, seed);
                    }
                }
            }
            for (int i = 0; i < MazeMap::kPictureWalls; i++) {
                SAMPLE_CHECK(samples, seen[static_cast<size_t>(i)] == 1, seed);
            }
            CHECK(map.tile(-1, 3) == MazeTile::BRICK);
            CHECK(map.tile(map.size(), 3) == MazeTile::BRICK);
        }

        OpenedMaze m(seed);
        const MazeMap& map = m.sim.map();
        const int n = map.cells();
        SAMPLE_CHECK(samples, reachable_cells(map) == cells, seed);
        check_closed_outside(map);
        const int extra = open_edges(map) - (cells - 1);
        SAMPLE_CHECK(samples, extra >= MazeMap::kExtraOpenings, seed);
        extra_total += extra;

        // 2 or 3 rooms: a 2x2 room opens the one pillar inside it, a 2x3 room
        // two; nothing else opens one.
        int pillars = 0;
        for (int y = 2; y < map.size() - 1; y += 2) {
            for (int x = 2; x < map.size() - 1; x += 2) {
                pillars += map.wall(x, y) ? 0 : 1;
            }
        }
        SAMPLE_CHECK(samples, pillars >= 2, seed);
        SAMPLE_CHECK(samples, pillars <= 6, seed);
        int open_blocks = 0;
        for (int cy = 0; cy + 1 < n; cy++) {
            for (int cx = 0; cx + 1 < n; cx++) {
                open_blocks += map.passage(cx, cy, 0) && map.passage(cx, cy, 1) &&
                                       map.passage(cx + 1, cy + 1, 2) &&
                                       map.passage(cx + 1, cy + 1, 3)
                                   ? 1
                                   : 0;
            }
        }
        SAMPLE_CHECK(samples, open_blocks >= 2, seed);

        // Start and exit stay dead ends walled by the boundary.
        SAMPLE_REQUIRE(samples, m.exit >= 0, seed);
        SAMPLE_REQUIRE(samples, m.start != m.exit, seed);
        for (int c : {m.start, m.exit}) {
            SAMPLE_CHECK(samples, passages(map, c % n, c / n) == 1, seed);
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    const int x = 2 * (c % n) + 1 + dx;
                    const int y = 2 * (c / n) + 1 + dy;
                    if (map.wall(x, y)) {
                        SAMPLE_CHECK(samples, map.boundary_wall(x, y), seed);
                    }
                }
            }
        }

        // Items stand in open cells; logos and rocks each in a cell of their own.
        std::vector<int> used(static_cast<size_t>(n * n), 0);
        int counts[5] = {};
        for (const MazeItem& item : m.sim.items()) {
            counts[static_cast<int>(item.kind)]++;
            SAMPLE_CHECK_FALSE(samples,
                               map.wall(static_cast<int>(item.x), static_cast<int>(item.y)), seed);
            if (item.kind != MazeItemKind::LOGO && item.kind != MazeItemKind::ROCK) {
                continue;
            }
            const int c = static_cast<int>(item.y) / 2 * n + static_cast<int>(item.x) / 2;
            SAMPLE_CHECK(samples, c != m.start, seed);
            SAMPLE_CHECK(samples, c != m.exit, seed);
            SAMPLE_CHECK(samples, used[static_cast<size_t>(c)]++ == 0, seed);
        }
        SAMPLE_CHECK(samples, counts[static_cast<int>(MazeItemKind::START)] == 1, seed);
        SAMPLE_CHECK(samples, counts[static_cast<int>(MazeItemKind::EXIT)] == 1, seed);
        SAMPLE_CHECK(samples, counts[static_cast<int>(MazeItemKind::LOGO)] == MazeSim::kLogoCount,
                     seed);
        SAMPLE_CHECK(samples, counts[static_cast<int>(MazeItemKind::ROCK)] == MazeSim::kRockCount,
                     seed);
        SAMPLE_CHECK(samples, counts[static_cast<int>(MazeItemKind::TOOLHEAD)] == 1, seed);
    }
    CHECK(extra_total >= 10 * 200);
}

TEST_CASE("a walker latched onto an island walks off it and reaches the exit",
          "[screensaver][maze]") {
    const MazeMap map = island_room();
    MazeWalker w;
    // Right hand on the island's west face, heading north.
    w.reset(1, 3, 3, false);
    w.set_stop_cell(0, 0);
    walk_to_stop(w, map, 12 * 49);
    CHECK(w.stopped());
    CHECK(w.recoveries() == 1);
}

TEST_CASE("every opened maze reaches its exit, rocks and all", "[screensaver][maze]") {
    for (uint32_t seed = 1; seed <= 100; seed++) {
        INFO("seed " << seed);
        std::minstd_rand rng(seed);
        MazeSim sim;
        TestFrame frame(16, 12, PixelFormat::XRGB8888);
        sim.init(frame.target, rng, 4, MazeArt{});
        std::vector<DirtyRect> dirty;
        for (int i = 0; i < 60000 && sim.exits_reached() == 0 && sim.abandoned() == 0; i++) {
            sim.step(100, frame.target, rng, dirty);
        }
        CHECK(sim.exits_reached() == 1);
        CHECK(sim.abandoned() == 0);
        CHECK(sim.walker().moves() <= sim.step_bound());
        if (seed == 1) {
            // A new run counts from zero.
            sim.init(frame.target, rng, 4, MazeArt{});
            CHECK(sim.exits_reached() == 0);
        }
    }
    // Per hand (the first and one per rock): an island lap, the way off and a boundary lap,
    // each at most every (cell, heading) state once.
    MazeSim sim;
    CHECK(sim.step_bound() ==
          (MazeSim::kRockCount + 1) * 3u * 4u * MazeSim::CELLS * MazeSim::CELLS);
}

TEST_CASE("a flat level gives the fog bands back", "[screensaver][maze]") {
    const size_t bands =
        2u * helix::ui::kMazeFogBands * MazeRenderer::kTex * MazeRenderer::kTex * 2u;
    MazeRenderer r;
    r.init(800, 480, PixelFormat::RGB565, MazeArt{}, 1);
    const size_t textured = r.heap_bytes();
    r.set_level(2);
    CHECK(textured - r.heap_bytes() >= bands);
    MazeRenderer flat;
    flat.init(800, 480, PixelFormat::RGB565, MazeArt{}, 2);
    CHECK(flat.heap_bytes() == r.heap_bytes());
}

TEST_CASE("a sprite behind a wall draws nothing; in front of it, it draws", "[screensaver][maze]") {
    // Corridor east along row 5; the camera looks down it at a logo.
    MazeMap map = corridor(11);
    MazeRenderer r;
    TestFrame frame(120, 80, PixelFormat::XRGB8888);
    r.init(frame.target.w, frame.target.h, PixelFormat::XRGB8888, MazeArt{});
    r.set_level(0);
    const MazePose pose{1.5f, 5.5f, 0.0f};

    r.render(map, {}, pose, 0.0f, 0, frame.target);
    std::vector<uint32_t> bare(r.internal_w() * r.internal_h());
    for (uint32_t x = 0; x < r.internal_w(); x++) {
        for (uint32_t y = 0; y < r.internal_h(); y++) {
            bare[x * r.internal_h() + y] = r.internal_pixel(x, y);
        }
    }
    auto changed = [&]() {
        size_t n = 0;
        for (uint32_t x = 0; x < r.internal_w(); x++) {
            for (uint32_t y = 0; y < r.internal_h(); y++) {
                n += r.internal_pixel(x, y) != bare[x * r.internal_h() + y] ? 1 : 0;
            }
        }
        return n;
    };

    // Beyond the east wall (x = 10) the logo is outside the corridor and hidden.
    std::vector<MazeItem> hidden{{MazeItemKind::LOGO, 12.5f, 5.5f, true}};
    r.render(map, hidden, pose, 0.0f, 0, frame.target);
    CHECK(changed() == 0);

    std::vector<MazeItem> visible{{MazeItemKind::LOGO, 5.5f, 5.5f, true}};
    r.render(map, visible, pose, 0.0f, 0, frame.target);
    CHECK(changed() > 0);

    std::vector<MazeItem> inactive{{MazeItemKind::LOGO, 5.5f, 5.5f, false}};
    r.render(map, inactive, pose, 0.0f, 0, frame.target);
    CHECK(changed() == 0);
}

TEST_CASE("picture walls read the right way round from all four sides", "[screensaver][maze]") {
    // Left half red, right half blue.
    MazeArt art;
    art.pictures.push_back(solid(2, 1, 0xFFFF0000u));
    art.pictures[0].argb[1] = 0xFF0000FFu;
    const int size = 15;
    std::vector<MazeTile> tiles(static_cast<size_t>(size * size), MazeTile::BRICK);
    for (int y = 1; y < size - 1; y++) {
        for (int x = 1; x < size - 1; x++) {
            tiles[static_cast<size_t>(y * size + x)] = MazeTile::OPEN;
        }
    }
    const int mid = size / 2;
    const int picture[4][2] = {{size - 1, mid}, {mid, size - 1}, {0, mid}, {mid, 0}};
    for (const auto& t : picture) {
        tiles[static_cast<size_t>(t[1] * size + t[0])] = MazeTile::PICTURE;
    }
    MazeMap map;
    map.set_tiles(size, tiles);
    MazeRenderer r;
    TestFrame frame(320, 200, PixelFormat::XRGB8888);
    r.init(320, 200, PixelFormat::XRGB8888, art);
    REQUIRE(r.picture_count() == 1);
    for (int heading = 0; heading < 4; heading++) {
        INFO("heading " << heading);
        // Three tiles back from the picture tile's centre, facing it.
        const MazePose pose{picture[heading][0] + 0.5f - 3.0f * helix::ui::kHeadingDx[heading],
                            picture[heading][1] + 0.5f - 3.0f * helix::ui::kHeadingDy[heading],
                            heading * helix::ui::kSaverPi * 0.5f};
        r.render(map, {}, pose, 0.0f, 0, frame.target);
        const uint32_t row = r.internal_h() / 2;
        const uint32_t left = r.internal_pixel(r.internal_w() / 2 - 10, row);
        const uint32_t right = r.internal_pixel(r.internal_w() / 2 + 10, row);
        // Fogged and, on the east-west faces, darkened: read which channel dominates.
        CHECK((left >> 16 & 0xFF) > 100);
        CHECK((left & 0xFF) < 60);
        CHECK((right & 0xFF) > 100);
        CHECK((right >> 16 & 0xFF) < 60);
    }
}

TEST_CASE("reduce_maze_image fits a box and keeps aspect", "[screensaver][maze]") {
    using helix::ui::MazeImage;
    using helix::ui::reduce_maze_image;
    const MazeImage big = reduce_maze_image(solid(128, 64, 0xFFFF0000u), 64);
    CHECK(big.w == 64);
    CHECK(big.h == 32);
    REQUIRE(big.argb.size() == 64u * 32u);
    for (uint32_t p : big.argb) {
        REQUIRE(p == 0xFFFF0000u);
    }
    const MazeImage small = reduce_maze_image(solid(10, 10, 0xFF123456u), 64);
    CHECK(small.w == 10);
    CHECK(small.h == 10);
    CHECK(small.argb == solid(10, 10, 0xFF123456u).argb);

    MazeImage pair = solid(2, 1, 0xFFFF0000u);
    pair.argb[1] = 0xFF0000FFu;
    const MazeImage one = reduce_maze_image(pair, 1);
    REQUIRE(one.w == 1);
    REQUIRE(one.h == 1);
    const uint32_t r = one.argb[0] >> 16 & 0xFF;
    const uint32_t b = one.argb[0] & 0xFF;
    CHECK((r == 127 || r == 128));
    CHECK((b == 127 || b == 128));

    // Left half clear white, right half opaque blue.
    MazeImage half = solid(4, 4, 0x00FFFFFFu);
    for (int y = 0; y < 4; y++) {
        half.argb[static_cast<size_t>(y * 4 + 2)] = 0xFF0000FFu;
        half.argb[static_cast<size_t>(y * 4 + 3)] = 0xFF0000FFu;
    }
    const MazeImage two = reduce_maze_image(half, 2);
    REQUIRE(two.w == 2);
    REQUIRE(two.h == 2);
    CHECK((two.argb[0] >> 24) == 0);
    CHECK(two.argb[1] == 0xFF0000FFu);
    CHECK(reduce_maze_image(MazeImage{}, 64).empty());
}

namespace {

/// A 15-tile room with picture walls at the east and north wall centres, given indices.
MazeMap two_picture_room(uint8_t east, uint8_t north) {
    const int size = 15;
    std::vector<MazeTile> tiles(static_cast<size_t>(size * size), MazeTile::BRICK);
    std::vector<uint8_t> pictures(tiles.size(), 0);
    for (int y = 1; y < size - 1; y++) {
        for (int x = 1; x < size - 1; x++) {
            tiles[static_cast<size_t>(y * size + x)] = MazeTile::OPEN;
        }
    }
    const size_t e = static_cast<size_t>((size / 2) * size + size - 1);
    const size_t n = static_cast<size_t>(size / 2);
    tiles[e] = MazeTile::PICTURE;
    pictures[e] = east;
    tiles[n] = MazeTile::PICTURE;
    pictures[n] = north;
    MazeMap map;
    map.set_tiles(size, tiles, pictures);
    return map;
}

/// The centre pixel facing east (heading 0) or north (heading 3) at the room's wall centres.
uint32_t centre_facing(MazeRenderer& r, const MazeMap& map, int heading) {
    TestFrame frame(160, 100, PixelFormat::XRGB8888);
    const MazePose pose = heading == 0 ? MazePose{14.0f - 3.0f, 7.5f, 0.0f}
                                       : MazePose{7.5f, 1.0f + 3.0f, -helix::ui::kSaverPi * 0.5f};
    r.render(map, {}, pose, 0.0f, 0, frame.target);
    return r.internal_pixel(r.internal_w() / 2, r.internal_h() / 2);
}

bool red_dominant(uint32_t p) {
    return (p >> 16 & 0xFF) > 100 && (p & 0xFF) < 60;
}

bool blue_dominant(uint32_t p) {
    return (p & 0xFF) > 100 && (p >> 16 & 0xFF) < 60;
}

} // namespace

TEST_CASE("picture walls show their own picture, wrapping past the last, from twelve at most",
          "[screensaver][maze]") {
    // An empty picture, red, blue and more than the walls' renderer holds.
    MazeArt art;
    art.pictures = {helix::ui::MazeImage{}, solid(4, 4, 0xFFFF0000u), solid(4, 4, 0xFF0000FFu)};
    for (int i = 0; i < 12; i++) {
        art.pictures.push_back(solid(4, 4, 0xFF000000u));
    }
    MazeRenderer r;
    r.init(160, 100, PixelFormat::XRGB8888, art);
    REQUIRE(r.picture_count() == helix::ui::kMazeMaxPictures);
    const MazeMap own = two_picture_room(0, 1);
    CHECK(red_dominant(centre_facing(r, own, 0)));
    CHECK(blue_dominant(centre_facing(r, own, 3)));
    const auto count = static_cast<uint8_t>(helix::ui::kMazeMaxPictures);
    const MazeMap wrapped = two_picture_room(count + 1, count);
    CHECK(blue_dominant(centre_facing(r, wrapped, 0)));
    CHECK(red_dominant(centre_facing(r, wrapped, 3)));
}

TEST_CASE("frames of every size, level and depth stay inside their rows", "[screensaver][maze]") {
    const std::pair<uint32_t, uint32_t> sizes[] = {{801, 481}, {799, 479}, {480, 272},
                                                   {5, 2},     {3, 3},     {1, 1}};
    const uint32_t dts[] = {16, 700, 33, 16, 50, 1, 16, 400};
    for (PixelFormat fmt : {PixelFormat::RGB565, PixelFormat::XRGB8888}) {
        for (const auto& [w, h] : sizes) {
            for (size_t level = 0; level < helix::ui::kMazeLevelCount; level++) {
                INFO(w << "x" << h << " level " << level << " bpp " << helix::ui::pixel_bytes(fmt));
                TestFrame frame(w, h, fmt);
                FrameTarget& target = frame.target;
                std::minstd_rand rng(w * 31 + h + static_cast<uint32_t>(level));
                MazeSim sim;
                sim.init(target, rng, level, MazeArt{});
                std::vector<DirtyRect> dirty;
                for (int i = 0; i < 24; i++) {
                    if (i == 8) {
                        sim.request_level(helix::ui::kMazeLevelCount - 1);
                    } else if (i == 16) {
                        sim.request_level(0);
                    }
                    sim.step(dts[i % 8], target, rng, dirty);
                }
                REQUIRE(frame.padding_intact());
            }
        }
    }
}

TEST_CASE("an RGB565 maze holds its frame and art at two bytes a pixel", "[screensaver][maze]") {
    MazeRenderer wide;
    MazeRenderer narrow;
    wide.init(800, 480, PixelFormat::XRGB8888, MazeArt{});
    narrow.init(800, 480, PixelFormat::RGB565, MazeArt{});
    // Everything per pixel halves; only the per-row and per-column tables stay the same size.
    CHECK(narrow.heap_bytes() * 10 < wide.heap_bytes() * 6);
}

TEST_CASE("each maze level shrinks the internal frame it draws", "[screensaver][maze]") {
    MazeRenderer r;
    r.init(800, 480, PixelFormat::RGB565, MazeArt{});
    r.set_level(0);
    CHECK(r.internal_w() == 800);
    CHECK(r.internal_h() == 480);
    r.set_level(3);
    CHECK(r.internal_w() == 200);
    CHECK(r.internal_h() == 120);
    r.set_level(4);
    CHECK(r.internal_w() == 200);
    CHECK(r.internal_h() == 120);
    r.set_level(99);
    CHECK(r.level() == 4);
    CHECK(r.level() == helix::ui::kMazeLevelCount - 1);

    // A run that starts low holds only the frame that level draws.
    MazeRenderer low;
    low.init(800, 480, PixelFormat::RGB565, MazeArt{}, 3);
    CHECK(low.internal_w() == 200);
    CHECK(r.heap_bytes() - low.heap_bytes() >= (800u * 480u - 200u * 120u) * 2u);
}

TEST_CASE("a cleared maze holds no render buffers", "[screensaver][maze]") {
    std::minstd_rand rng(4);
    MazeSim sim;
    TestFrame frame(160, 96, PixelFormat::XRGB8888);
    sim.init(frame.target, rng, 0, MazeArt{});
    REQUIRE(sim.renderer().heap_bytes() > 160u * 96u * 4u);
    sim.clear();
    CHECK(sim.renderer().heap_bytes() == 0);
    CHECK(sim.items().capacity() == 0);
    CHECK(sim.map().size() == 0);
}

TEST_CASE("touching a rock flips the view and swaps hands; reaching the exit starts a new maze",
          "[screensaver][maze]") {
    std::minstd_rand rng(17);
    MazeSim sim;
    TestFrame frame(48, 32, PixelFormat::XRGB8888);
    sim.init(frame.target, rng, 3, MazeArt{});
    std::vector<DirtyRect> dirty;
    bool saw_flip = false;
    bool saw_left = false;
    // Every cell of a perfect maze is on the wall walk, so both rocks and the exit come up.
    for (int i = 0; i < 40000 && sim.mazes() < 2; i++) {
        sim.step(50, frame.target, rng, dirty);
        const float flip = sim.flip();
        saw_flip = saw_flip || (flip > 0.0f && flip < 1.0f);
        saw_left = saw_left || sim.walker().left_handed();
        if (!sim.flipping()) {
            // Upside down exactly while following the left wall, once the flip settles.
            REQUIRE((flip == 1.0f) == sim.walker().left_handed());
        }
    }
    CHECK(saw_flip);
    CHECK(saw_left);
    CHECK(sim.mazes() >= 2);
}

namespace {

PrintHistoryJob history_job(const std::string& filename, std::vector<ThumbnailInfo> thumbnails) {
    PrintHistoryJob job;
    job.filename = filename;
    job.thumbnails = std::move(thumbnails);
    return job;
}

} // namespace

TEST_CASE("history art candidates: each file once, its thumbnails largest first",
          "[screensaver][maze]") {
    using helix::ui::history_art_candidates;
    const std::vector<PrintHistoryJob> jobs{
        history_job("sub/a.gcode", {{".thumbs/a-32.png", 32, 32}, {".thumbs/a-300.png", 300, 300}}),
        history_job("b.gcode", {}),
        history_job("c.gcode", {{".thumbs/c.png", 300, 300}}),
        history_job("sub/a.gcode", {{".thumbs/a-32.png", 32, 32}}),
    };
    const auto all = history_art_candidates(jobs, 5);
    REQUIRE(all.size() == 2);
    CHECK(all[0] == std::vector<std::string>{"sub/.thumbs/a-300.png", "sub/.thumbs/a-32.png"});
    CHECK(all[1] == std::vector<std::string>{".thumbs/c.png"});
    const auto first = history_art_candidates(jobs, 1);
    REQUIRE(first.size() == 1);
    CHECK(first[0] == all[0]);
    // A thumbnail too big to decode goes after the ones that fit.
    const auto big = history_art_candidates(
        {history_job("d.gcode", {{"d-600.png", 600, 600}, {"d-100.png", 100, 100}})}, 5);
    REQUIRE(big.size() == 1);
    CHECK(big[0] == std::vector<std::string>{"d-100.png", "d-600.png"});
}

TEST_CASE("cached art paths take one cached key per candidate within their probes",
          "[screensaver][maze]") {
    using helix::ui::cached_art_paths;
    const std::map<std::string, std::string> cache{{"k1", "A:/c/1.bin"}, {"k3", "A:/c/3.png"}};
    std::vector<std::string> asked;
    const helix::ui::MazeArtLookup lookup = [&](const std::string& key) {
        asked.push_back(key);
        const auto it = cache.find(key);
        return it == cache.end() ? std::string() : it->second;
    };
    const std::vector<helix::ui::MazeArtCandidate> candidates{{"k0", "k1"}, {"k2"}, {"k3"}};
    CHECK(cached_art_paths(candidates, lookup, 5, 10) ==
          std::vector<std::string>{"A:/c/1.bin", "A:/c/3.png"});
    asked.clear();
    CHECK(cached_art_paths(candidates, lookup, 1, 10) == std::vector<std::string>{"A:/c/1.bin"});
    CHECK(asked == std::vector<std::string>{"k0", "k1"});
    asked.clear();
    CHECK(cached_art_paths(candidates, lookup, 5, 2) == std::vector<std::string>{"A:/c/1.bin"});
    CHECK(asked == std::vector<std::string>{"k0", "k1"});
    CHECK(cached_art_paths(candidates, lookup, 5, 10, {"A:/c/1.bin"}) ==
          std::vector<std::string>{"A:/c/3.png"});
}

TEST_CASE("maze art mixes recent prints, other files and the printer", "[screensaver][maze]") {
    using helix::ui::MazeArtSources;
    using helix::ui::mix_maze_art;
    using V = std::vector<std::string>;
    const MazeArtSources full{{"r1", "r2", "r3"}, {"f1", "f2"}, "p"};
    CHECK(mix_maze_art(full, 12) == V{"r1", "f1", "p", "r2", "f2", "r3"});
    CHECK(mix_maze_art(full, 3) == V{"r1", "f1", "p"});
    CHECK(mix_maze_art(MazeArtSources{{"a"}, {"a", "b"}, ""}, 12) == V{"a", "b"});
    CHECK(mix_maze_art(MazeArtSources{{}, {}, "p"}, 12) == V{"p"});
    CHECK(mix_maze_art(MazeArtSources{}, 12).empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "the maze saver hangs the art its source gives, within limits",
                 "[screensaver][maze]") {
    using V = std::vector<std::string>;
    const std::string icon = "A:assets/images/helix-icon-64.png";
    const std::string benchy = "A:assets/images/benchy_thumbnail_white.png";
    const std::string folder = "A:assets/images/folder.png";
    const std::string printer = "A:assets/images/printer_200.png";
    // 1929 x 1869: over the side cap for a thumbnail.
    const std::string huge = "A:assets/images/printers/snapmaker-u1.png";
    V many;
    for (const char* lang : {"de", "en", "es", "fr", "it", "ja", "pt", "ru", "zh"}) {
        many.push_back(std::string("A:assets/images/flags/flag_") + lang + ".png");
    }
    many.insert(many.end(), {icon, benchy, folder});
    constexpr uint32_t kNoBudget = std::numeric_limits<uint32_t>::max();
    struct Row {
        const char* name;
        helix::ui::MazeArtSources sources;
        uint32_t budget_ms; ///< unbounded, so the count does not depend on the machine's speed
        size_t hung;
    };
    const Row rows[] = {
        {"all three kinds", {{icon, benchy}, {folder}, printer}, kNoBudget, 4},
        {"no decode past the budget", {{icon}, {}, printer}, 0, 0},
        {"missing and oversized", {{"A:/nonexistent.png", huge, folder}, {}, ""}, kNoBudget, 1},
        {"oversized printer picture", {{}, {}, huge}, kNoBudget, 0},
        {"printer picture alone", {{}, {}, printer}, kNoBudget, 1},
        {"more than twelve", {{}, many, printer}, kNoBudget, helix::ui::kMazeMaxPictures},
        {"none, so brick", {}, kNoBudget, 0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.name);
        MazeScreensaver saver;
        saver.set_art_source([&row] { return row.sources; });
        saver.set_art_decode_budget_ms(row.budget_ms);
        saver.start();
        REQUIRE(saver.is_active());
        CHECK(saver.sim().renderer().picture_count() == row.hung);
        saver.stop();
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "the maze's cache lookup reads, never writes",
                 "[screensaver][maze]") {
    namespace fs = std::filesystem;
    const std::string key = "maze-test/x.png";
    const std::string path = get_thumbnail_cache().get_cache_path(
        helix::thumbnail_cache_id(helix::ThumbnailSource::Moonraker, key));
    fs::create_directories(fs::path(path).parent_path());
    fs::copy_file("assets/images/helix-icon-64.png", path, fs::copy_options::overwrite_existing);
    // Long stale, so a freshness check would throw it away.
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(24 * 365 * 25);
    fs::last_write_time(path, old);

    CHECK(helix::ui::maze_cached_thumbnail(key) == "A:" + path);
    REQUIRE(fs::exists(path));
    // Parenthesised so Catch2 does not print the operands: libc++'s file clock
    // counts in __int128, which std::ostream cannot write.
    CHECK((fs::last_write_time(path) == old));
    CHECK(helix::ui::maze_cached_thumbnail("maze-test/not-cached.png").empty());
    CHECK(helix::ui::maze_cached_thumbnail("").empty());
    // A listing that names local files caches under that source; the lookup finds those too.
    const std::string local = get_thumbnail_cache().get_cache_path(
        helix::thumbnail_cache_id(helix::ThumbnailSource::LocalFile, "maze-test/local.png"));
    fs::copy_file("assets/images/helix-icon-64.png", local, fs::copy_options::overwrite_existing);
    CHECK(helix::ui::maze_cached_thumbnail("maze-test/local.png") == "A:" + local);
    fs::remove(local);
    fs::remove(path);
}

TEST_CASE_METHOD(LVGLTestFixture, "print select lists the printer files' thumbnail keys",
                 "[screensaver][maze]") {
    PrintSelectPanel panel(get_printer_state(), nullptr);
    std::vector<PrintFileData> files(4);
    files[0].filename = "a.gcode";
    files[0].original_thumbnail_url = "a.png";
    files[1].filename = "b.gcode";
    files[2].filename = "sub/c.gcode";
    files[2].original_thumbnail_url = "sub/b.png";
    files[3].filename = "dir";
    files[3].is_dir = true;
    files[3].original_thumbnail_url = "dir.png";
    PrintSelectPanelTestAccess::set_files(panel, std::move(files));
    CHECK(panel.printer_thumbnail_keys() == std::vector<std::string>{"a.png", "sub/b.png"});
}

#endif // HELIX_ENABLE_SCREENSAVER

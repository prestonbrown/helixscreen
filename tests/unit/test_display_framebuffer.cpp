// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/drm_mode_matching.h"
#include "color_transform.h"
#include "drm_rotation_strategy.h"
#include "fbdev_signal_clear.h"
#include "framebuffer_fill.h"

#include <lvgl/lvgl.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("find_preferred_mode_index: the first preferred, else the first", "[drm_mode_matching]") {
    CHECK(find_preferred_mode_index(
              {{1920, 1080, 60, false}, {1280, 720, 60, true}, {800, 480, 60, true}}) == 1);
    CHECK(find_preferred_mode_index({{1920, 1080, 60, false}, {800, 480, 60, false}}) == 0);
    CHECK(find_preferred_mode_index({}) == DrmModeMatch::kNoMatch);
}

TEST_CASE("find_best_downscale_mode steps an oversize preferred mode down", "[drm_mode_matching]") {
    struct Row {
        const char* name;
        std::vector<DrmModeInfo> modes;
        int index; ///< against a 1920 threshold
    };
    const Row rows[] = {
        {"preferred within threshold",
         {{1920, 1080, 60, true}, {1280, 720, 60, false}},
         DrmModeMatch::kNoMatch},
        {"both axes at threshold", {{1920, 1920, 60, true}}, DrmModeMatch::kNoMatch},
        {"highest sub-threshold",
         {{2560, 1440, 60, true},
          {1920, 1080, 60, false},
          {1280, 720, 60, false},
          {640, 480, 60, false}},
         1},
        {"portrait panel",
         {{1440, 2560, 60, true}, {720, 1280, 60, false}, {480, 800, 60, false}},
         1},
        {"tie broken by refresh",
         {{2560, 1440, 60, true}, {1920, 1080, 30, false}, {1920, 1080, 60, false}},
         2},
        {"nothing small enough",
         {{2560, 1440, 60, true}, {3840, 2160, 30, false}},
         DrmModeMatch::kNoMatch},
        {"empty list", {}, DrmModeMatch::kNoMatch},
        {"preferred not first",
         {{1280, 720, 60, false}, {1440, 2560, 60, true}, {1920, 1080, 60, false}},
         2},
        // With no preferred flag, mode 0 stands in for it.
        {"unflagged, mode 0 small",
         {{1280, 720, 60, false}, {2560, 1440, 60, false}},
         DrmModeMatch::kNoMatch},
        {"unflagged, mode 0 large", {{2560, 1440, 60, false}, {1920, 1080, 60, false}}, 1},
        {"one axis over", {{1920, 2560, 60, true}, {1280, 720, 60, false}}, 1},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(find_best_downscale_mode(row.modes, 1920) == row.index);
    }
}

// DRM plane rotation: choose_drm_rotation_strategy() is pure logic, kept free of
// HELIX_DISPLAY_DRM and libdrm headers.

// Bits mirrored from drm_mode.h.
static constexpr uint64_t kRot0 = (1 << 0);   // 0x1
static constexpr uint64_t kRot90 = (1 << 1);  // 0x2
static constexpr uint64_t kRot180 = (1 << 2); // 0x4
static constexpr uint64_t kRot270 = (1 << 3); // 0x8

static constexpr uint64_t kMaskAll = kRot0 | kRot90 | kRot180 | kRot270; // 0xF
static constexpr uint64_t kMask0180 = kRot0 | kRot180;                   // 0x5 (VC4)
static constexpr uint64_t kMask0Only = kRot0;                            // 0x1
static constexpr uint64_t kMaskNone = 0;                                 // no rotation property

// The plane's SRC and CRTC rectangles stay at the panel's own width and height while LVGL
// keeps laying out at that resolution, so a quarter turn never goes to the plane, whatever
// its mask advertises (amdgpu reports 0xF, Pi 3B vc4 0x35).
TEST_CASE("the DRM rotation strategy follows angle, plane mask and presentation",
          "[display][drm][rotation][egl]") {
    using S = DrmRotationStrategy;
    constexpr uint64_t kMaskPi3b = kRot0 | kRot180 | (1 << 4) | (1 << 5); // 0x35, with reflections
    struct Row {
        uint64_t angle;
        uint64_t mask;
        bool egl;
        S strategy;
    };
    const Row rows[] = {
        {kRot0, kMaskAll, false, S::NONE},        {kRot0, kMaskNone, false, S::NONE},
        {kRot180, kMaskAll, false, S::HARDWARE},  {kRot180, kMask0180, false, S::HARDWARE},
        {kRot180, kMaskPi3b, false, S::HARDWARE}, {kRot180, kMask0Only, false, S::SOFTWARE},
        {kRot180, kMaskNone, false, S::SOFTWARE}, {kRot90, kMaskAll, false, S::SOFTWARE},
        {kRot90, kRot90, false, S::SOFTWARE},     {kRot90, kMaskPi3b, false, S::SOFTWARE},
        {kRot90, kMask0180, false, S::SOFTWARE},  {kRot90, kMaskNone, false, S::SOFTWARE},
        {kRot270, kMaskAll, false, S::SOFTWARE},  {kRot270, kRot270, false, S::SOFTWARE},
        {kRot0, kMaskNone, true, S::NONE},        {kRot90, kMaskNone, true, S::GPU},
        {kRot180, kMask0Only, true, S::GPU},      {kRot270, kMask0180, true, S::GPU},
    };
    for (const Row& row : rows) {
        CAPTURE(row.angle, row.mask, row.egl);
        CHECK(choose_drm_rotation_strategy(row.angle, row.mask, row.egl) == row.strategy);
    }
}

TEST_CASE("each DRM rotation strategy sets LVGL's rotation and render mode",
          "[display][drm][rotation][egl]") {
    // The plane rotating and LVGL rotating too applies the transform twice (#1275). The
    // dumb-buffer flush reads LVGL's angle to reverse the pixels, which needs a full frame.
    struct Row {
        DrmRotationStrategy strategy;
        LvglRotationAction action;
        bool full_render;
    };
    const Row rows[] = {
        {DrmRotationStrategy::NONE, LvglRotationAction::CLEAR_TO_ZERO, false},
        {DrmRotationStrategy::HARDWARE, LvglRotationAction::CLEAR_TO_ZERO, false},
        {DrmRotationStrategy::SOFTWARE, LvglRotationAction::APPLY_REQUESTED, true},
        {DrmRotationStrategy::GPU, LvglRotationAction::APPLY_REQUESTED, false},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.strategy));
        CHECK(lvgl_rotation_action_for(row.strategy) == row.action);
        CHECK(drm_rotation_needs_full_render(row.strategy) == row.full_render);
    }
}

// ColorTransform::select_flush_region, the slice of a flush's px_map the LUT
// walk must cover (prestonbrown/helixscreen#1592)

namespace {

lv_area_t make_area(int x1, int y1, int x2, int y2) {
    return lv_area_t{x1, y1, x2, y2};
}

// Minimal stand-in for the display's active draw buffer: the region rule only
// reads header.stride.
lv_draw_buf_t dbuf_with_stride(uint32_t stride) {
    lv_draw_buf_t db{};
    db.header.stride = stride;
    return db;
}

} // namespace

TEST_CASE("region + apply_area transform the dirty rect, not the buffer origin",
          "[display][1592]") {
    // A 100x60 XRGB8888 buffer at a kernel-style 832-byte pitch, filled with
    // mid gray. Warmth +40 lifts R and cuts B, so a transformed pixel is
    // distinguishable from an untouched one channel-wise.
    constexpr int W = 100;
    constexpr int H = 60;
    constexpr uint32_t kStride = 832;
    std::vector<uint8_t> buf(static_cast<size_t>(kStride) * H, 0);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            uint8_t* px = &buf[static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4];
            px[0] = px[1] = px[2] = 0x80; // B = G = R mid gray (BGRA in memory)
            px[3] = 0xFF;
        }
    }

    helix::ColorTransform ct;
    ct.set(1.0f, 40, 0); // warmth only
    REQUIRE_FALSE(ct.is_identity());

    const lv_area_t area = make_area(40, 20, 69, 39);
    lv_draw_buf_t dbuf = dbuf_with_stride(kStride);
    const auto reg = helix::ColorTransform::select_flush_region(
        &dbuf, area, LV_COLOR_FORMAT_XRGB8888, LV_DISPLAY_RENDER_MODE_DIRECT);

    ct.apply_area(buf.data(), static_cast<int>(reg.stride_bytes), reg.x, reg.y,
                  lv_area_get_width(&area), lv_area_get_height(&area), LV_COLOR_FORMAT_XRGB8888);

    const auto r_at = [&](int x, int y) {
        return buf[static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4 + 2];
    };
    // Inside the dirty rect, including its far corner: warm transform applied.
    REQUIRE(r_at(40, 20) > 0x80);
    REQUIRE(r_at(69, 39) > 0x80);
    // Outside: untouched, including the origin a width-derived, origin-anchored
    // walk would have recoloured instead.
    REQUIRE(r_at(0, 0) == 0x80);
    REQUIRE(r_at(99, 59) == 0x80);
}

// The SIGTERM fast exit blanks the framebuffer with clear_framebuffer_signal_safe():
// open/write/close over a path, length and depth the fbdev backend cached at
// startup. 32bpp gets opaque black pixels, other depths zeros.
// A regular file stands in for /dev/fb0 here; write(2) from offset 0 behaves the
// same on both.

namespace fs = std::filesystem;

namespace {

struct FakeFramebuffer {
    std::string path;

    explicit FakeFramebuffer(size_t bytes) {
        path = (fs::temp_directory_path() / ("helix_fb_signal_clear_" + std::to_string(::getpid())))
                   .string();
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        const std::vector<char> ones(bytes, static_cast<char>(0xFF));
        out.write(ones.data(), static_cast<std::streamsize>(ones.size()));
    }
    ~FakeFramebuffer() {
        helix::cache_framebuffer_for_signal("", 0, 0);
        std::error_code ec;
        fs::remove(path, ec);
    }

    std::vector<unsigned char> contents() const {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
};

} // namespace

TEST_CASE("clear_framebuffer_signal_safe blanks by depth, and only a registered framebuffer",
          "[fbdev][signal_safe]") {
    struct Row {
        const char* name;
        size_t bytes;
        int bpp;
        bool registered;
        uint32_t word; ///< every 4-byte group afterwards
    };
    // 16bpp is not a multiple of the write chunk, so the short final write is exercised.
    const Row rows[] = {
        {"16bpp zeros", 3 * 4096 + 120, 16, true, 0u},
        {"32bpp opaque black", 2 * 4096 + 64, 32, true, 0xFF000000u},
        {"deregistered is untouched", 4096, 16, false, 0xFFFFFFFFu},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        FakeFramebuffer fb(row.bytes);
        REQUIRE(helix::cache_framebuffer_for_signal(fb.path, row.bytes, row.bpp));
        if (!row.registered)
            CHECK_FALSE(helix::cache_framebuffer_for_signal("", row.bytes, row.bpp));

        helix::clear_framebuffer_signal_safe();

        const auto bytes = fb.contents();
        REQUIRE(bytes.size() == row.bytes);
        bool all_match = true;
        for (size_t i = 0; i + 4 <= bytes.size(); i += 4) {
            uint32_t word = 0;
            std::memcpy(&word, &bytes[i], sizeof(word));
            all_match = all_match && word == row.word;
        }
        CHECK(all_match);
    }
}

TEST_CASE("cache_framebuffer_for_signal rejects a zero length and an oversized path",
          "[fbdev][signal_safe]") {
    // A path that cannot exist: a case that aborts before deregistering must
    // never leave the dev box's real framebuffer as the target.
    const std::string missing = "/nonexistent/helix-test-fb";
    CHECK_FALSE(helix::cache_framebuffer_for_signal(missing, 0, 32));
    CHECK_FALSE(helix::cache_framebuffer_for_signal(std::string(300, 'x'), 4096, 32));
    CHECK(helix::cache_framebuffer_for_signal(missing, 4096, 32));
    helix::clear_framebuffer_signal_safe();
    helix::cache_framebuffer_for_signal("", 0, 0);
}

TEST_CASE("fill_framebuffer writes the depth's pixel", "[fbdev][display]") {
    std::vector<uint32_t> fb(4, 0xDEADBEEFu);

    SECTION("32bpp stores ARGB unchanged") {
        helix::fill_framebuffer(fb.data(), 16, 32, 0xFF102030u);
        CHECK(std::all_of(fb.begin(), fb.end(), [](uint32_t p) { return p == 0xFF102030u; }));
    }
    SECTION("16bpp converts to RGB565") {
        helix::fill_framebuffer(fb.data(), 16, 16, 0xFFFF8040u);
        const auto* px = reinterpret_cast<const uint16_t*>(fb.data());
        CHECK(std::all_of(px, px + 8, [](uint16_t p) { return p == 0xFC08u; }));
    }
    SECTION("any other depth is zeroed") {
        helix::fill_framebuffer(fb.data(), 16, 24, 0xFFFFFFFFu);
        CHECK(std::all_of(fb.begin(), fb.end(), [](uint32_t p) { return p == 0u; }));
    }
    SECTION("the depth comes from the stride, 32 without a width") {
        CHECK(helix::framebuffer_fill_bpp(800, 1600) == 16);
        CHECK(helix::framebuffer_fill_bpp(0, 1600) == 32);
    }
}

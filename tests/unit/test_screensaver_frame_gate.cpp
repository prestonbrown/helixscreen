// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/screensaver_test_access.h"
#include "lvgl/src/display/lv_display_private.h"
#include "screensaver_base.h"

#include <cstdint>
#include <iterator>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::DirtyRect;
using helix::ui::SaverBase;

namespace {

constexpr uint32_t kGatePeriodsMs[] = {16};

/// A saver that dirties a few separate boxes every frame and records each frame's time.
class GateSaver : public SaverBase {
  public:
    ScreensaverType type() const override {
        return ScreensaverType::STARFIELD;
    }
    std::vector<uint32_t> frame_dts;
    size_t max_areas = helix::ui::kSaverMaxDirtyAreas;

  protected:
    std::optional<lv_color_format_t> canvas_format() const override {
        return LV_COLOR_FORMAT_XRGB8888;
    }
    bool on_start() override {
        return true;
    }
    void on_frame(uint32_t dt_ms, std::vector<DirtyRect>& dirty) override {
        frame_dts.push_back(dt_ms);
        dirty = {{0, 0, 9, 9}, {100, 100, 109, 109}, {200, 50, 209, 59}};
    }
    void on_stop() override {}
    size_t max_dirty_areas() const override {
        return max_areas;
    }
    size_t ladder_size() const override {
        return std::size(kGatePeriodsMs);
    }
    uint32_t ladder_period_ms(size_t level) const override {
        return kGatePeriodsMs[level];
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a saver waiting for the refresh holds frames the display has not shown",
                 "[screensaver][screensaver_parts]") {
    ScopedGlobalRefreshHold clean_hold;
    GateSaver saver;
    ScreensaverStopOnExit<GateSaver> stop_on_exit{saver};
    saver.set_waits_for_refresh(true);
    saver.start();
    REQUIRE(saver.is_active());

    advance_saver(saver, 16);
    // Due again before the display refreshed: held, its time carried on.
    advance_saver(saver, 16);
    advance_saver(saver, 16);
    REQUIRE(saver.frame_dts.size() == 1);
    lv_refr_now(lv_display_get_default());
    advance_saver(saver, 16);
    REQUIRE(saver.frame_dts.size() == 2);
    CHECK(saver.frame_dts[1] == 48);

    // A display that never refreshes holds kMaxHeldFrames frames at most.
    for (uint32_t i = 0; i < SaverBase::kMaxHeldFrames + 1; i++) {
        advance_saver(saver, 10);
    }
    REQUIRE(saver.frame_dts.size() == 3);
    CHECK(saver.frame_dts[2] == 10 * (SaverBase::kMaxHeldFrames + 1));
}

TEST_CASE_METHOD(LVGLTestFixture, "a saver that does not wait draws every frame",
                 "[screensaver][screensaver_parts]") {
    ScopedGlobalRefreshHold clean_hold;
    GateSaver saver;
    ScreensaverStopOnExit<GateSaver> stop_on_exit{saver};
    saver.start();
    for (int i = 0; i < 3; i++) {
        advance_saver(saver, 16);
    }
    CHECK(saver.frame_dts == std::vector<uint32_t>{16, 16, 16});
}

TEST_CASE_METHOD(LVGLTestFixture, "a saver invalidates no more canvas areas than it allows",
                 "[screensaver][screensaver_parts]") {
    ScopedGlobalRefreshHold clean_hold;
    lv_display_t* display = lv_display_get_default();
    for (const size_t max_areas : {size_t{1}, size_t{3}}) {
        CAPTURE(max_areas);
        GateSaver saver;
        ScreensaverStopOnExit<GateSaver> stop_on_exit{saver};
        saver.max_areas = max_areas;
        saver.start();
        lv_refr_now(display);
        advance_saver(saver, 16);
        uint32_t areas = 0;
        for (uint32_t i = 0; i < display->inv_p; i++) {
            areas += display->inv_area_joined[i] ? 0 : 1;
        }
        CHECK(areas == max_areas);
        saver.stop();
        lv_refr_now(display);
    }
}

#endif // HELIX_ENABLE_SCREENSAVER

// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_timelapse_player_overlay.cpp
 * @brief The player overlay puts every video's frames on screen, not only the first one's
 *
 * Run with: ./build/bin/helix-tests "[timelapse][player][overlay]"
 *
 * The overlay is one object for the whole process and builds a fresh widget
 * tree on every open. Each case plays videos through it from an in-process
 * FrameSource whose frames are one solid byte value, and reads the bytes back
 * out of whatever buffer the on-screen image draws from.
 */

#include "ui_overlay_timelapse_player.h"

#if HELIX_HAS_TIMELAPSE_VIEWER

#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "runtime_config.h"
#include "timelapse_frame_source.h"

#include <array>
#include <chrono>
#include <memory>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix::timelapse;

namespace helix::ui {

class TimelapsePlayerOverlayTestAccess {
  public:
    /// Every later open plays frames filled with @p fill instead of a real file.
    static void use_fake_video(TimelapsePlayerOverlay& p, uint8_t fill) {
        p.decoder_overrides_.probe = [](const std::atomic<bool>&) {
            VideoInfo info;
            info.width = 160;
            info.height = 120;
            info.fps = 30.0;
            info.duration_s = 60.0;
            return std::optional<VideoInfo>(info);
        };
        p.decoder_overrides_.make_source = [fill]() -> std::unique_ptr<FrameSource> {
            return std::make_unique<SolidSource>(fill);
        };
    }
    static void use_real_backend(TimelapsePlayerOverlay& p) {
        p.decoder_overrides_ = {};
    }
    /// One tick of the presentation timer, which the test pump never fires.
    static void present(TimelapsePlayerOverlay& p) {
        p.present_frame();
    }

  private:
    class SolidSource : public FrameSource {
      public:
        explicit SolidSource(uint8_t fill) : fill_(fill) {}
        bool open(double, FrameSize out, RawPixelFormat format) override {
            bytes_ = frame_bytes(out, format);
            return true;
        }
        FrameRead next_frame(std::vector<uint8_t>& dst, int) override {
            dst.assign(bytes_, fill_);
            return FrameRead::Frame;
        }
        void close(bool) override {}

      private:
        uint8_t fill_;
        size_t bytes_ = 0;
    };
};

} // namespace helix::ui

using helix::ui::TimelapsePlayerOverlayTestAccess;

namespace {

class PlayerOverlayFixture : public LVGLUITestFixture {
  protected:
    ScopedRuntimeConfig scoped_config_;

    PlayerOverlayFixture() {
        get_runtime_config()->test_mode = true;
        for (auto& p : panels_) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels_.data());
    }

    ~PlayerOverlayFixture() override {
        TimelapsePlayerOverlayTestAccess::use_real_backend(
            helix::ui::get_global_timelapse_player());
        StaticPanelRegistry::instance().destroy_all();
        settle();
    }

    void settle() {
        for (int i = 0; i < 3; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(20);
        }
    }

    /// The first byte of what the on-screen image draws, or -1 with nothing to draw.
    static int shown_byte() {
        lv_obj_t* frame = lv_obj_find_by_name(lv_screen_active(), "video_frame");
        if (!frame) {
            return -1;
        }
        const auto* buf = static_cast<const lv_draw_buf_t*>(lv_image_get_src(frame));
        if (!buf || !buf->data) {
            return -1;
        }
        return buf->data[0];
    }

    /// Open the player on a video of @p fill frames and wait for one on screen.
    int play_and_wait(uint8_t fill) {
        auto& player = helix::ui::get_global_timelapse_player();
        TimelapsePlayerOverlayTestAccess::use_fake_video(player, fill);
        helix::ui::open_timelapse_player("/fake/video.mp4", "video");
        // The decoder paces frames on the real clock: give it real time.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (shown_byte() != fill && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            helix::ui::UpdateQueue::instance().drain();
            TimelapsePlayerOverlayTestAccess::present(player);
        }
        return shown_byte();
    }

    void close_player() {
        NavigationManager::instance().go_back();
        settle();
    }

    std::array<lv_obj_t*, kUiPanelCount> panels_{};
};

} // namespace

TEST_CASE_METHOD(PlayerOverlayFixture,
                 "timelapse player: every video opened in the process reaches the screen",
                 "[timelapse][player][overlay]") {
    CHECK(play_and_wait(0x40) == 0x40);
    close_player();

    CHECK(play_and_wait(0x80) == 0x80);
    close_player();

    CHECK(play_and_wait(0x40) == 0x40);
    close_player();
}

#endif // HELIX_HAS_TIMELAPSE_VIEWER

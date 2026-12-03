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
#include "core/http_executor.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "runtime_config.h"
#include "timelapse_frame_source.h"
#include "timelapse_stream.h"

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
    static void use_fake_video(TimelapsePlayerOverlay& p, uint8_t fill, double fps = 30.0) {
        p.decoder_overrides_.probe = [fps](const std::atomic<bool>&) {
            VideoInfo info;
            info.width = 160;
            info.height = 120;
            info.fps = fps;
            info.duration_s = 60.0;
            return std::optional<VideoInfo>(info);
        };
        p.decoder_overrides_.make_source = [fill]() -> std::unique_ptr<FrameSource> {
            return std::make_unique<SolidSource>(fill);
        };
    }
    /// Every later open fails to read the video's size: nothing is ever decoded.
    static void use_unreadable_video(TimelapsePlayerOverlay& p) {
        p.decoder_overrides_.probe = [](const std::atomic<bool>&) {
            return std::optional<VideoInfo>();
        };
        p.decoder_overrides_.make_source = nullptr;
    }
    /// Every later open shows one frame filled with @p fill, then fails.
    static void use_video_failing_after_a_frame(TimelapsePlayerOverlay& p, uint8_t fill) {
        use_fake_video(p, fill);
        p.decoder_overrides_.make_source = [fill]() -> std::unique_ptr<FrameSource> {
            return std::make_unique<SolidSource>(fill, 1);
        };
    }
    /// Every later open reads the video's size until @p release is set,
    /// ignoring cancel, as a connect or TLS handshake on the network does.
    static void use_uncancellable_probe(TimelapsePlayerOverlay& p,
                                        std::shared_ptr<std::atomic<bool>> release) {
        p.decoder_overrides_.probe = [release](const std::atomic<bool>&) {
            while (!release->load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return std::optional<VideoInfo>();
        };
        p.decoder_overrides_.make_source = nullptr;
    }
    /// Every later open plays 240 fps frames filled with @p fill, counting each read in @p reads.
    static void use_counted_video(TimelapsePlayerOverlay& p, uint8_t fill,
                                  std::shared_ptr<std::atomic<int>> reads) {
        use_fake_video(p, fill, 240.0);
        p.decoder_overrides_.make_source = [fill, reads]() -> std::unique_ptr<FrameSource> {
            return std::make_unique<CountedSource>(fill, reads);
        };
    }
    /// Stops the decoder as closing the player does; true when none is left.
    static bool stop_decoder(TimelapsePlayerOverlay& p) {
        p.stop_decoder();
        return p.decoder_ == nullptr;
    }
    static bool failed(const TimelapsePlayerOverlay& p) {
        return p.state_ == TimelapsePlayerOverlay::kFailed;
    }
    static void use_real_backend(TimelapsePlayerOverlay& p) {
        p.decoder_overrides_ = {};
    }
    /// One tick of the presentation timer, which the test pump never fires.
    static void present(TimelapsePlayerOverlay& p) {
        p.present_frame();
    }

  private:
    class CountedSource;
    class SolidSource : public FrameSource {
      public:
        /// @p frames_before_failure < 0: frames forever.
        explicit SolidSource(uint8_t fill, int frames_before_failure = -1)
            : fill_(fill), frames_left_(frames_before_failure) {}
        bool open(double, FrameSize out, RawPixelFormat format) override {
            bytes_ = frame_bytes(out, format);
            return true;
        }
        FrameRead next_frame(std::vector<uint8_t>& dst, int) override {
            if (frames_left_ == 0) {
                return FrameRead::Failed;
            }
            if (frames_left_ > 0) {
                --frames_left_;
            }
            dst.assign(bytes_, fill_);
            return FrameRead::Frame;
        }
        void close(bool) override {}

      private:
        uint8_t fill_;
        int frames_left_;
        size_t bytes_ = 0;
    };
    class CountedSource : public SolidSource {
      public:
        CountedSource(uint8_t fill, std::shared_ptr<std::atomic<int>> reads)
            : SolidSource(fill), reads_(std::move(reads)) {}
        FrameRead next_frame(std::vector<uint8_t>& dst, int timeout_ms) override {
            reads_->fetch_add(1);
            return SolidSource::next_frame(dst, timeout_ms);
        }

      private:
        std::shared_ptr<std::atomic<int>> reads_;
    };
};

} // namespace helix::ui

using helix::ui::TimelapsePlayerOverlayTestAccess;

namespace {

/// A remote file the overrides never read.
class EmptyReader : public helix::IFileRangeReader {
  public:
    Result read_at(uint64_t, uint8_t*, size_t) override {
        return {helix::RangeReadStatus::End, 0};
    }
    uint64_t size() const override {
        return 0;
    }
    void cancel() override {}
};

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

    /// Opens the player on a stream of nothing (the overrides stand in for
    /// the decoder); @p handed_back counts the hand-backs to download.
    static void open_stream(int& handed_back) {
        helix::ui::open_timelapse_stream(
            [] {
                return std::make_shared<StreamedVideo>(std::make_unique<EmptyReader>(), "tl.mp4");
            },
            "tl.mp4", [&handed_back] { ++handed_back; });
    }

    /// Pumps the UI until @p done or two seconds pass.
    template <typename Done> void pump_until(Done done) {
        auto& player = helix::ui::get_global_timelapse_player();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!done() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            helix::ui::UpdateQueue::instance().drain();
            TimelapsePlayerOverlayTestAccess::present(player);
        }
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

TEST_CASE_METHOD(PlayerOverlayFixture,
                 "timelapse player: a stream that never shows a frame is handed back to download",
                 "[timelapse][player][overlay]") {
    auto& player = helix::ui::get_global_timelapse_player();
    TimelapsePlayerOverlayTestAccess::use_unreadable_video(player);
    int handed_back = 0;
    open_stream(handed_back);
    pump_until([&] { return handed_back > 0; });
    CHECK(handed_back == 1);
    settle();
    CHECK_FALSE(player.is_visible());
}

TEST_CASE_METHOD(PlayerOverlayFixture,
                 "timelapse player: a stream that fails after showing frames stays failed in place",
                 "[timelapse][player][overlay]") {
    auto& player = helix::ui::get_global_timelapse_player();
    TimelapsePlayerOverlayTestAccess::use_video_failing_after_a_frame(player, 0x60);
    int handed_back = 0;
    open_stream(handed_back);
    pump_until([&] { return TimelapsePlayerOverlayTestAccess::failed(player); });
    CHECK(TimelapsePlayerOverlayTestAccess::failed(player));
    CHECK(shown_byte() == 0x60);
    CHECK(handed_back == 0);
    close_player();
}

TEST_CASE_METHOD(PlayerOverlayFixture,
                 "timelapse player: closing a stream never waits on its network read",
                 "[timelapse][player][overlay]") {
    auto& player = helix::ui::get_global_timelapse_player();
    auto release = std::make_shared<std::atomic<bool>>(false);
    TimelapsePlayerOverlayTestAccess::use_uncancellable_probe(player, release);
    int handed_back = 0;
    open_stream(handed_back);
    settle();
    REQUIRE(player.is_visible());

    // The read ends on its own 200 ms on, or as soon as the stop returns.
    std::atomic<bool> stop_returned{false};
    std::thread network([&] {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        while (!stop_returned.load() && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        release->store(true);
    });
    const auto t0 = std::chrono::steady_clock::now();
    const bool stopped = TimelapsePlayerOverlayTestAccess::stop_decoder(player);
    const auto took = std::chrono::steady_clock::now() - t0;
    stop_returned.store(true);
    network.join();
    CHECK(stopped);
    CHECK(took < std::chrono::milliseconds(50));
    close_player();
    CHECK(handed_back == 0);
}

TEST_CASE_METHOD(
    PlayerOverlayFixture,
    "timelapse player: a closed stream stops decoding at once while the executor is busy",
    "[timelapse][player][overlay]") {
    auto& player = helix::ui::get_global_timelapse_player();
    auto reads = std::make_shared<std::atomic<int>>(0);
    TimelapsePlayerOverlayTestAccess::use_counted_video(player, 0x50, reads);
    int handed_back = 0;
    open_stream(handed_back);
    pump_until([&] { return reads->load() > 2; });
    REQUIRE(reads->load() > 2);

    // Every fast-lane worker busy: the decoder's join waits in the queue.
    auto busy = std::make_shared<std::atomic<bool>>(true);
    for (int i = 0; i < 4; ++i) {
        (void)helix::http::HttpExecutor::fast().submit([busy] {
            while (busy->load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }
    REQUIRE(TimelapsePlayerOverlayTestAccess::stop_decoder(player));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const int at_stop = reads->load();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    const int later = reads->load();
    busy->store(false);
    CHECK(later == at_stop);
    close_player();
}

#endif // HELIX_HAS_TIMELAPSE_VIEWER

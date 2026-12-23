// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_remote_screen_manager.cpp
 * @brief Routing tests for RemoteScreenManager.
 */

#include "remote_screen_manager.h"
#include "remote_screen_sink.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

// Records routing behavior. wants_frames() == (wants_ && started_) so a sink
// whose start() left it unstarted never receives frames.
class FakeSink : public RemoteScreenSink {
  public:
    bool start_returns_ = true; // what start() reports
    bool wants_ = true;         // "enabled" flag
    bool started_ = false;

    int on_frame_count_ = 0;
    RemoteScreenFrame last_frame_{};

    bool start() override {
        started_ = start_returns_;
        return start_returns_;
    }

    void stop() override {
        started_ = false;
    }

    bool wants_frames() const override {
        return wants_ && started_;
    }

    void on_frame(const RemoteScreenFrame& frame) override {
        ++on_frame_count_;
        last_frame_ = frame;
    }

    const char* name() const override {
        return "FakeSink";
    }
};

RemoteScreenFrame make_frame() {
    RemoteScreenFrame f;
    static const uint8_t px = 0xAB;
    f.px_map = &px;
    f.x1 = 10;
    f.y1 = 20;
    f.x2 = 41;
    f.y2 = 51;
    f.disp_w = 480;
    f.disp_h = 320;
    f.color_format = 16; // arbitrary lv_color_format_t value
    f.src_stride = 128;
    return f;
}

} // namespace

TEST_CASE("RemoteScreenManager: only a willing, started sink receives frames", "[remote_screen]") {
    RemoteScreenManager mgr;
    REQUIRE_FALSE(mgr.any_active());
    mgr.on_frame(make_frame()); // no sinks: safe

    auto willing = std::make_unique<FakeSink>();
    auto quiet = std::make_unique<FakeSink>();
    quiet->wants_ = false;
    auto failed = std::make_unique<FakeSink>();
    failed->start_returns_ = false;
    auto* willing_r = willing.get();
    auto* quiet_r = quiet.get();
    auto* failed_r = failed.get();
    mgr.add_sink(std::move(willing));
    mgr.add_sink(std::move(quiet));
    mgr.add_sink(std::move(failed));
    mgr.start();

    REQUIRE(mgr.any_active());
    const RemoteScreenFrame f = make_frame();
    mgr.on_frame(f);

    CHECK(willing_r->on_frame_count_ == 1);
    CHECK(willing_r->last_frame_.px_map == f.px_map);
    CHECK(quiet_r->on_frame_count_ == 0);
    CHECK(failed_r->on_frame_count_ == 0);
}

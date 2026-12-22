// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "main_loop_handler.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::application;

TEST_CASE("MainLoopHandler: the screenshot fires once, at its delay", "[mainloop][application]") {
    MainLoopHandler handler;
    MainLoopHandler::Config config;
    config.screenshot_enabled = true;
    config.screenshot_delay_ms = 1000;
    handler.init(config, 0);

    handler.on_frame(999);
    CHECK_FALSE(handler.should_take_screenshot());
    handler.on_frame(1000);
    CHECK(handler.should_take_screenshot());
    handler.mark_screenshot_taken();
    handler.on_frame(2000);
    CHECK_FALSE(handler.should_take_screenshot());

    config.screenshot_enabled = false;
    handler.init(config, 0);
    handler.on_frame(5000);
    CHECK_FALSE(handler.should_take_screenshot());
}

TEST_CASE("MainLoopHandler: auto-quit counts from the start, and 0 is off",
          "[mainloop][application]") {
    MainLoopHandler handler;
    MainLoopHandler::Config config;
    config.timeout_sec = 5;
    handler.init(config, 1000);

    handler.on_frame(5999);
    CHECK_FALSE(handler.should_quit());
    handler.on_frame(6000);
    CHECK(handler.should_quit());

    config.timeout_sec = 0;
    handler.init(config, 0);
    handler.on_frame(100000);
    CHECK_FALSE(handler.should_quit());
}

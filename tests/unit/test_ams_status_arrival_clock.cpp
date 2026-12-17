// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A status frame is timed by when it came off the wire, not by when the main
// thread got to it: a countdown Klipper publishes (a drying cycle's end) must
// not lose the seconds the frame sat in the UI queue.

#include "../test_helpers/backend_harness.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "reactor_clock.h"

#include <chrono>

#include "../catch_amalgamated.hpp"

using helix::AmsBackendHappyHareTestHelper;
using helix::ReactorClock;
using helix::test::WiredBackend;

namespace {

ReactorClock::LocalClock::time_point at(double seconds) {
    return ReactorClock::LocalClock::time_point(
        std::chrono::duration_cast<ReactorClock::LocalClock::duration>(
            std::chrono::duration<double>(seconds)));
}

/// A drying cycle ending 240 minutes after reactor second 1000, in a frame
/// stamped as reactor second 1060.
nlohmann::json drying_frame() {
    return {{"params", nlohmann::json::array({{{"mmu",
                                                {{"drying",
                                                  {{{"temp", 55},
                                                    {"time", 240},
                                                    {"humidity_target", nullptr},
                                                    {"start_time", 1000.0},
                                                    {"end_time", 1000.0 + 240 * 60}}}}}}},
                                              1060.0})}};
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "A status frame's countdown starts when it arrived, not when it was processed",
                 "[ams][happy_hare][dryer][drying_cycle][reactor_clock]") {
    WiredBackend<AmsBackendHappyHareTestHelper> backend;
    backend.initialize_test_gates(4);
    double local_now = 5000.0;
    HappyHareTestAccess::local_clock(backend) = [&local_now] { return at(local_now); };
    REQUIRE(backend.start().success());
    helix::ui::UpdateQueue::instance().drain();

    // The frame arrives; the UI queue gets to it a minute later.
    REQUIRE(backend.wire().fake_client().fire_notification("notify_status_update", drying_frame()));
    local_now += 60.0;
    helix::ui::UpdateQueue::instance().drain();

    // 240 min cycle, frame stamped 1060 s: the minute the frame waited has
    // already run off the cycle (15400 s end, 1120 s on the reactor clock now).
    CHECK(backend.get_dryer_info(0).remaining_min == 238);

    // And the clock keeps counting from there.
    local_now += 600.0;
    CHECK(backend.get_dryer_info(0).remaining_min == 228);
}

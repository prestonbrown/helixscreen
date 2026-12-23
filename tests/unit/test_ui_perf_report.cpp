// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_overlay_open_trace.h"
#include "ui_perf_report.h"

#include "system/debug_bundle_collector.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::nav::OverlayOpenTracker;

namespace {
int g_root_a = 0;
int g_root_b = 0;
} // namespace

TEST_CASE("OverlayOpenTracker edge cases", "[overlay_open_trace]") {
    OverlayOpenTracker t;

    SECTION("two overlays stacked in one pass both end at the frame that shows them") {
        t.requested(&g_root_a, "A", true, 0.0);
        t.requested(&g_root_b, "B", true, 5.0);
        t.pushed(&g_root_a);
        t.pushed(&g_root_b);
        t.frame_drawn(30.0);
        REQUIRE(t.records().size() == 2);
        CHECK(t.records()[0].last_ms == Catch::Approx(30.0));
        CHECK(t.records()[1].last_ms == Catch::Approx(25.0));
    }

    SECTION("a second request for the same root replaces the first") {
        t.requested(&g_root_a, "A", true, 0.0);
        t.requested(&g_root_a, "A", false, 50.0);
        t.pushed(&g_root_a);
        t.frame_drawn(60.0);
        CHECK(t.records()[0].opens == 1);
        CHECK(t.records()[0].builds == 1);
        CHECK(t.records()[0].last_ms == Catch::Approx(10.0));
    }

    SECTION("an open with no frame for too long goes stale, pushed or not") {
        t.requested(&g_root_a, "A", true, 0.0);
        t.requested(&g_root_b, "B", true, 0.0);
        t.pushed(&g_root_b); // a push that ran while the display slept
        t.frame_drawn(OverlayOpenTracker::kStaleMs + 1.0);
        CHECK_FALSE(t.awaiting_frame());
        CHECK(t.records()[0].opens == 0);
        CHECK(t.records()[1].opens == 0);
    }
}

TEST_CASE("OverlayOpenTracker keeps the first build's work and the last open's",
          "[overlay_open_trace][ui_work]") {
    using helix::ui::UiWorkSample;
    OverlayOpenTracker t;
    t.requested(&g_root_a, "LEDs", true, 0.0, UiWorkSample{10, 1, 5, 500}, 1);
    t.pushed(&g_root_a);
    t.frame_drawn(40.0, UiWorkSample{210, 4, 6, 690});
    REQUIRE(t.records().size() == 1);
    const auto& r = t.records()[0];
    CHECK(r.first_build.widgets_created == 200);
    CHECK(r.first_build.widgets_deleted == 10);
    CHECK(r.first_build.forced_layouts == 3);
    CHECK(r.first_build.sync_refreshes == 1);

    // A reopen of the kept tree builds nothing: the last open changes, the first build stays.
    t.requested(&g_root_a, "LEDs", false, 100.0, UiWorkSample{210, 4, 6, 690}, 0);
    t.pushed(&g_root_a);
    t.frame_drawn(120.0, UiWorkSample{212, 5, 7, 692});
    CHECK(r.last.widgets_created == 2);
    CHECK(r.last.forced_layouts == 1);
    CHECK(r.first_build.widgets_created == 200);

    const nlohmann::json j = helix::ui_perf_to_json({true, {}, t.records()});
    CHECK(j["overlays"][0]["first_build"]["created"] == 200);
    CHECK(j["overlays"][0]["first_build"]["deleted"] == 10);
    CHECK(j["overlays"][0]["last_work"]["forced_layouts"] == 1);
}

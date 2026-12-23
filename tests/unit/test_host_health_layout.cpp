// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_host_health_layout.cpp
 * @brief decide_host_health_layout() at each rung boundary, idle and printing, and the
 * texts the Glance rung and the readouts compose.
 *
 * The needs below are boxes of the shape HostHealthWidget measures at the medium tier;
 * the budgets are the content boxes of the design's pixel-budget table (the widget's
 * chrome at medium is 9px on each axis). The widget tests pin the real measured values.
 *
 * Run with: ./build/bin/helix-tests "[host_health][layout]"
 */

#include "src/ui/panel_widgets/host_health_layout.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using status::HealthCause;

TEST_CASE("host_health layout: the Glance text follows the cause", "[host_health][layout]") {
    const HostHealthReadings r{93, 812, 45, 412};
    CHECK(format_glance_text(HealthCause::None, r) == "93%");
    CHECK(format_glance_text(HealthCause::HostCpu, r) == "93%");
    CHECK(format_glance_text(HealthCause::HostTemp, r) == "81\xc2\xb0");
    CHECK(format_glance_text(HealthCause::McuLoad, r) == "45%");
    CHECK(format_glance_text(HealthCause::DiskFree, r) == "412M");
    CHECK(format_glance_text(HealthCause::Throttle, r) == "!");
    CHECK(format_glance_text(HealthCause::McuRetransmit, r) == "!");

    const HostHealthReadings big{10, 600, 0, 18841};
    CHECK(format_glance_text(HealthCause::DiskFree, big) == "18G");

    // A reported zero reads 0%. A reading the host does not report draws a dash.
    const HostHealthReadings idle{0, 500, 0, 412};
    CHECK(format_glance_text(HealthCause::HostCpu, idle) == "0%");
    CHECK(format_glance_text(HealthCause::McuLoad, idle) == "0%");
    const HostHealthReadings none;
    CHECK(format_glance_text(HealthCause::None, none) == "--");
    CHECK(format_glance_text(HealthCause::HostTemp, none) == "--");
    CHECK(format_glance_text(HealthCause::McuLoad, none) == "--");
    CHECK(format_glance_text(HealthCause::DiskFree, none) == "--");
}

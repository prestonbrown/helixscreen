// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_alsa_clock_keepalive.cpp
 * @brief Which outputs must keep their audio clock running while idle.
 *
 * HDMI and S/PDIF receivers mute while they re-lock a restarted clock, longer than a
 * UI sound lasts (#1337). Other outputs park the render thread when idle. A sink is
 * recognized from either the device string or the driver's PCM name: each alone misses
 * real hardware.
 */

#include "alsa_clock_keepalive.h"

#include "../catch_amalgamated.hpp"

using helix::audio::device_needs_clock_keepalive;

TEST_CASE("Clock keepalive: HDMI and S/PDIF outputs keep their clock, codecs park",
          "[audio][keepalive]") {
    struct Row {
        const char* device; ///< the caller's device string
        const char* pcm;    ///< the driver's PCM name
        bool keepalive;
    };
    const Row rows[] = {
        {"plughw:CARD=vc4hdmi0,DEV=0", "", true},
        {"plughw:CARD=allwinnerhdmi,DEV=0", "", true},
        // A device addressed by index gives nothing to match; the driver's name does.
        {"hw:1,0", "hdmi i2s-hifi-0", true},
        {"iec958:CARD=Intel,DEV=0", "", true},
        {"hw:0,1", "SPDIF Out", true},
        {"plughw:CARD=HDMI,DEV=0", "", true}, // case does not matter
        {"hw:2,0", "HDMI Audio Out", true},
        // Parking saves ~172 writer wakeups a second beside Klipper.
        {"plughw:CARD=Codec,DEV=0", "CDC PCM Codec-0", false},
        {"default", "", false},
        {"hw:0,0", "Media Stream sunxi-ahub-aif1-0", false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.device, row.pcm);
        CHECK(device_needs_clock_keepalive(row.device, row.pcm) == row.keepalive);
    }
}

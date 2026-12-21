// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/components/helixapp/setup_hint_policy.h. That
//                 is production firmware code; this gate only scans include/ and src/, so
//                 a firmware/ include reads to it as no include at all.

/**
 * @file test_esp32_setup_hint_policy.cpp
 * @brief Only the setup hint's own button ends the first-run WiFi portal.
 */

#include "firmware/helixscreen-esp32/components/helixapp/setup_hint_policy.h"

#include "../catch_amalgamated.hpp"

using helix::esp::on_setup_hint_closed;
using helix::esp::SetupHintAction;
using helix::esp::SetupHintClose;

TEST_CASE("the setup hint's Settings button ends the portal", "[esp32][setup_hint]") {
    CHECK(on_setup_hint_closed(SetupHintClose::SettingsButton, true) == SetupHintAction::EndPortal);
}

TEST_CASE("a stray tap that closes the setup hint leaves the portal up and shows the hint again",
          "[esp32][setup_hint]") {
    CHECK(on_setup_hint_closed(SetupHintClose::Dismissed, true) == SetupHintAction::ShowAgain);
}

TEST_CASE("a hint closed after the portal ended is not shown again", "[esp32][setup_hint]") {
    CHECK(on_setup_hint_closed(SetupHintClose::Dismissed, false) == SetupHintAction::Nothing);
}

TEST_CASE("with no saved network the portal outlasts its time cap", "[esp32][setup_hint]") {
    CHECK(helix::esp::on_portal_cap(false) == helix::esp::PortalCapAction::Extend);
}

TEST_CASE("with a saved network the portal closes at its time cap", "[esp32][setup_hint]") {
    CHECK(helix::esp::on_portal_cap(true) == helix::esp::PortalCapAction::Close);
}

TEST_CASE("a hint is built only while the portal runs and nobody asked it to end",
          "[esp32][setup_hint]") {
    CHECK(helix::esp::hint_may_show(true, false));
    // A re-show queued just before "Use Settings Instead" runs after the button.
    CHECK_FALSE(helix::esp::hint_may_show(true, true));
    CHECK_FALSE(helix::esp::hint_may_show(false, false));
}

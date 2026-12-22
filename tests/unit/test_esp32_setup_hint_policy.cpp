// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/components/helixapp/setup_hint_policy.h. That
//                 is production firmware code; this gate only scans include/ and src/, so
//                 a firmware/ include reads to it as no include at all.

#include "firmware/helixscreen-esp32/components/helixapp/setup_hint_policy.h"

#include "../catch_amalgamated.hpp"

using helix::esp::on_setup_hint_closed;
using helix::esp::SetupHintAction;
using helix::esp::SetupHintClose;

TEST_CASE("only the setup hint's own button ends the portal", "[esp32][setup_hint]") {
    CHECK(on_setup_hint_closed(SetupHintClose::SettingsButton, true) == SetupHintAction::EndPortal);
    // A stray tap leaves the portal up and shows the hint again, while the portal still runs.
    CHECK(on_setup_hint_closed(SetupHintClose::Dismissed, true) == SetupHintAction::ShowAgain);
    CHECK(on_setup_hint_closed(SetupHintClose::Dismissed, false) == SetupHintAction::Nothing);
    // At the time cap the portal stays only with no saved network to fall back to.
    CHECK(helix::esp::on_portal_cap(false) == helix::esp::PortalCapAction::Extend);
    CHECK(helix::esp::on_portal_cap(true) == helix::esp::PortalCapAction::Close);
    CHECK(helix::esp::hint_may_show(true, false));
    // A re-show queued just before "Use Settings Instead" runs after the button.
    CHECK_FALSE(helix::esp::hint_may_show(true, true));
    CHECK_FALSE(helix::esp::hint_may_show(false, false));
}

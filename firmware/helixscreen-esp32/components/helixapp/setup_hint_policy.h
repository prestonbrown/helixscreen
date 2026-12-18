// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// While the first-run WiFi portal runs, a hint on the screen names the SoftAP to join
// and the address to open. Free of ESP-IDF so the host suite tests the decision;
// provisioning_esp.cpp maps the modal's callbacks onto it.

namespace helix::esp {

/// How the setup hint went away.
enum class SetupHintClose {
    SettingsButton, ///< "Use Settings Instead": the user chose on-screen setup.
    Dismissed,      ///< A backdrop tap, ESC, or a sweep of the modal stack.
};

/// What provisioning does about it.
enum class SetupHintAction {
    EndPortal, ///< Take the SoftAP down; Settings > Network takes over.
    ShowAgain, ///< The portal is still up, so its instructions come back.
    Nothing,   ///< The portal already closed; the hint has nothing to point at.
};

/// Only the hint's own button ends the portal. Any other close leaves the portal
/// running, and the hint comes back for as long as it does: a stray tap on a
/// fresh install must not take away the only setup path it shows.
inline SetupHintAction on_setup_hint_closed(SetupHintClose how, bool portal_running) {
    if (how == SetupHintClose::SettingsButton) {
        return SetupHintAction::EndPortal;
    }
    return portal_running ? SetupHintAction::ShowAgain : SetupHintAction::Nothing;
}

} // namespace helix::esp

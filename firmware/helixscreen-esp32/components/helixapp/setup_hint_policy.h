// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// While the first-run WiFi portal runs, a hint on the screen names the SoftAP to join
// and the address to open, and a time cap decides when an unused portal gives up. Free of ESP-IDF
// so the host suite tests the decision; provisioning_esp.cpp maps the modal's callbacks onto it.

namespace helix::esp {

/// How the setup hint went away.
enum class SetupHintClose {
    SettingsButton, ///< "Use Settings Instead": the user chose on-screen setup.
    Dismissed,      ///< A close the hint cannot refuse: hot reload, a sweep of the modal stack.
};

/// What provisioning does about it.
enum class SetupHintAction {
    EndPortal, ///< Take the SoftAP down; Settings > Network takes over.
    ShowAgain, ///< The portal is still up, so its instructions come back.
    Nothing,   ///< The portal already closed; the hint has nothing to point at.
};

/// Whether a hint may be built now. @p portal_running: the portal's loop has not exited.
/// @p portal_ending: the Settings button asked it to end, and the loop has yet to notice.
/// A show queued before either must not outlive the portal it points at.
inline bool hint_may_show(bool portal_running, bool portal_ending) {
    return portal_running && !portal_ending;
}

/// Only the hint's own button ends the portal. Any other close leaves the portal
/// running, and the hint comes back for as long as it does: a stray tap on a
/// fresh install must not take away the only setup path it shows.
inline SetupHintAction on_setup_hint_closed(SetupHintClose how, bool portal_running) {
    if (how == SetupHintClose::SettingsButton) {
        return SetupHintAction::EndPortal;
    }
    return portal_running ? SetupHintAction::ShowAgain : SetupHintAction::Nothing;
}

/// What the portal does each time its time cap comes round.
enum class PortalCapAction {
    Close,  ///< Take the SoftAP down and let the bounded startup wait run.
    Extend, ///< Keep the portal up for another cap.
};

/// The cap exists so a board with a saved network gets on to joining it. With no saved
/// network the portal is the only setup screen, and closing it leaves nothing to do, so
/// it stays up until it is used, the button is pressed, or the station joins.
inline PortalCapAction on_portal_cap(bool saved_network) {
    return saved_network ? PortalCapAction::Close : PortalCapAction::Extend;
}

} // namespace helix::esp

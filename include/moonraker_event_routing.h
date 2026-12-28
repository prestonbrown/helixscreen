// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "moonraker_events.h"

namespace helix {

/**
 * @brief What MoonrakerManager should do with an incoming event
 *
 * One route per way MoonrakerManager handles an event, so the mapping is total
 * and testable without a client, a UI, or an event loop.
 */
enum class MoonrakerEventRoute {
    Ignore,                ///< Suppressed — caller logs the reason, shows nothing
    RecoveryDisconnected,  ///< Unified recovery dialog, DISCONNECTED reason
    RecoveryShutdown,      ///< Unified recovery dialog, SHUTDOWN reason
    ConnectionFailedModal, ///< Change-Address prompt (not a plain OK-only alert)
    ErrorToast,            ///< NOTIFY_ERROR_T with the decision's title
    WarningToast,          ///< NOTIFY_WARNING
    SuccessToast,          ///< Toast only, no notification-history row
    LoginRefusedPrompt,    ///< Says the printer needs an API key, with a way to enter it
    LoginRefusedToast,     ///< The same message as an error toast, when a modal is open
    HistoryWarning         ///< Warning row in notification history only, once per text
};

/// Why an event was suppressed. Only meaningful when route == Ignore; lets the
/// caller log a message that names the reason.
enum class MoonrakerEventSuppression {
    None,
    DiscoveryDeferred, ///< Klippy not yet gate-acceptable; retried automatically
    Wizard,            ///< First connection during the setup wizard, not a reconnect
    KlippyReady        ///< Klippy-ready is an internal lifecycle event; the recovery UI owns
                       ///< the user signal
};

/**
 * @brief Routing decision for one Moonraker event
 *
 * `title_tag` is the UNTRANSLATED source string. Translating it is the caller's
 * job, done where the title is shown.
 */
struct MoonrakerEventDecision {
    MoonrakerEventRoute route;
    const char* title_tag; ///< Untranslated; nullptr when the route needs no title
    MoonrakerEventSuppression suppressed_because;
};

/**
 * @brief Decide how to present a Moonraker event
 *
 * Pure and total: no LVGL, no clock, no globals. The caller samples the wizard
 * and modal state and passes them in.
 *
 * @param type          Event type
 * @param is_error      MoonrakerEvent::is_error
 * @param wizard_active Setup wizard is on screen; suppresses non-error toasts and the
 *                      connection-failed prompt, never the recovery dialogs
 * @param modal_active  A modal is already open (see the CONNECTION_FAILED note below)
 */
MoonrakerEventDecision decide_moonraker_event(MoonrakerEventType type, bool is_error,
                                              bool wizard_active, bool modal_active = false);

/// The untranslated message for a refused login: the printer needs an API key, or rejected
/// the one configured for it.
const char* login_refused_message(bool key_configured);

} // namespace helix

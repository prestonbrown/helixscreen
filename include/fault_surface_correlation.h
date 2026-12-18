// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>

/**
 * @brief Correlation between "the router surfaced this fault" and
 *        AmsErrorBridge's last-resort fallback.
 *
 * One physical fault reaches the user through two independent observers:
 *
 *  (a) GcodeErrorRouter, off Klipper's `!!` broadcast — classified, then
 *      presented as a modal or a toast;
 *  (b) AmsErrorBridge, off the AmsAction::ERROR edge in printer status — a
 *      backstop that toasts `operation_detail` when nothing else surfaced
 *      the fault at all (AFC's stuck-action timeout raises ERROR with no
 *      `ErrorEvent` and no `!!` line, so the spinner would otherwise just
 *      stop, which reads as success).
 *
 * The bridge's "is this already visible" check can see the shared
 * RecoveryModalPresenter and AmsPanel's error dialog, but it cannot see a
 * toast — `ToastManager::is_visible()` is blanket, and using it would let any
 * unrelated toast silence a genuine fault. Nor can it see the plain
 * `ui_notification_error(..., modal=true)` the router raises for a CRITICAL
 * event with no recovery action. This registry closes both gaps by carrying
 * the one thing the bridge lacks: an identity for *which* fault got surfaced.
 *
 * The registry is deliberately one-directional in effect:
 *
 *  - the router records everything it surfaces, in both `detail` and
 *    `raw_detail` form, because the bridge holds AFC's `operation_detail` and
 *    only ever sees one of the two spellings;
 *  - the bridge records its own fallback toast. The router's TOAST arms
 *    consult every record; its modal arms consult only records of a dialog.
 *    A modal is never suppressed by a prior toast — the modal carries the
 *    recovery actions, so downgrading it to "already covered" would lose the
 *    only actionable thing on screen.
 *
 * The bridge's match is EXACT-STRING, same reasoning as rpc_error_correlation: AFC emits
 * `!! <msg>` and queues the byte-identical string into `AFC.message`, so the
 * two channels agree exactly. Substring matching would let one fault mask an
 * unrelated one that happens to share a phrase, which is precisely the
 * "suppressed a genuine second fault" failure this must not have.
 *
 * The window (3 s) spans the causal gap between the channels: AFC emits `!!`
 * and only then calls `pause_print()`, so the status delta that raises
 * error_state — and with it the bridge's ERROR edge — trails the broadcast by
 * a Moonraker round trip. It is far too short to mask a fault the user could
 * have acted on in between.
 */
namespace helix::fault_surface_correlation {

/// Record that `detail` was put in front of the user by some surfacing path.
/// `as_modal` marks a dialog rather than a toast. Empty strings are ignored.
void record_surfaced(const std::string& detail, bool as_modal = false);

/// True if `detail` exactly matches something surfaced inside the window.
/// Always prunes expired entries before checking.
[[nodiscard]] bool was_recently_surfaced(const std::string& detail);

/// True if `detail` is, or only wraps, something surfaced inside the window:
/// the whole text, or the part after a ": ", is exactly the surfaced message.
/// Firmware often raises a cause and then the same cause under its context
/// ("X", then "Filament change error: X"); that prefix adds nothing a second
/// toast should show. A further line after the cause still surfaces, except
/// "Pausing print": the print status already shows the pause. One that merely
/// mentions the phrase surfaces too. The router's toast arms use this; the
/// bridge keeps the exact match.
[[nodiscard]] bool was_recently_surfaced_within(const std::string& detail);

/// Like was_recently_surfaced_within(), but only a dialog counts as having
/// surfaced the cause, and only a wrapper matches: an identical repeat is left
/// to the dialog layer, which knows whether the first one is still open. The
/// router's modal arms use this: a toast never stands down a dialog, which
/// carries the recovery actions.
[[nodiscard]] bool modal_recently_surfaced_within(const std::string& detail);

/// Whether `text` is `cause`, or `cause` behind a "<context>: " prefix,
/// optionally followed by a "Pausing print" line. Trailing whitespace and
/// line endings are ignored.
[[nodiscard]] bool only_wraps(const std::string& text, const std::string& cause);

/// How many faults have been surfaced since startup. A caller that waits notes
/// it and compares later: a change means a fault reached the user meanwhile.
[[nodiscard]] uint64_t surfaced_count();

/// Drop all records — for tests. Called from HelixTestFixture::reset_all().
void clear_for_test();

} // namespace helix::fault_surface_correlation

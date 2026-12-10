// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>

/**
 * @brief Whether a filament backend has earned the runout surface of a paused job.
 *
 * A backend declaring raises_runout_fault_during_job shows its own runout fault,
 * so HelixScreen's runout guidance stays off a paused print. That ownership holds
 * only once the backend's fault dialog is on screen: if none appears within
 * kBackendFaultGraceMs of the pause, the print is paused with nothing telling the
 * user why, and the guidance shows after all. Main thread only; times are LVGL
 * ticks.
 */
namespace helix::runout_ownership {

/**
 * How long a runout pause waits for the backend's own fault.
 *
 * Sized on the slowest declared path, a box whose runout handler runs only after
 * Klipper's PAUSE macro has parked the head and purged: about 11 s of measured
 * motion plus the park and wipe moves. The budget behind the number is in
 * docs/devel/FILAMENT_BACKEND_CFS.md.
 */
inline constexpr uint32_t kBackendFaultGraceMs = 30000;

/// Record that a fault dialog went on screen now. Called by every surface that
/// presents a printer or filament-system fault as a dialog.
void note_fault_dialog_shown();

/// Forget the last fault dialog. For tests.
void clear_for_test();

enum class Surface {
    Backend,      ///< The backend's fault is up, or the backend is acting on the runout
    AwaitBackend, ///< Still inside the grace: ask again at recheck_in_ms()
    Ours,         ///< The grace passed with no backend fault: HelixScreen shows its guidance
};

struct Facts {
    uint32_t now = 0;
    /// When the pause sample was taken; nullopt when it is of unknown age (it was
    /// first seen in a replayed snapshot).
    std::optional<uint32_t> paused_at;
    std::optional<uint32_t> last_fault_dialog;
    /// The backend is moving filament for this runout itself: an operation in
    /// progress, or an endless-spool backup it swaps to.
    bool backend_resolving = false;
};

[[nodiscard]] Surface decide(const Facts& facts);

/// Milliseconds until decide() may answer differently; meaningful for AwaitBackend.
[[nodiscard]] uint32_t recheck_in_ms(const Facts& facts);

/// The facts as they stand: the last fault dialog, the active backend's state and
/// lv_tick_get(), around the given pause sample time.
[[nodiscard]] Facts current_facts(std::optional<uint32_t> paused_at);

} // namespace helix::runout_ownership

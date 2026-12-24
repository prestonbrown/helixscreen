// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <lvgl.h>
#include <optional>

namespace helix {
struct ErrorEvent;
}

/**
 * @brief Whether a filament backend has earned the runout surface of a paused job.
 *
 * A backend declaring raises_runout_fault_during_job shows its own runout fault,
 * so HelixScreen's runout guidance stays off a paused print. That ownership holds
 * only once the filament system's fault dialog is on screen: if none appears
 * within the backend's runout_fault_grace_s of the pause, the print is paused with
 * nothing telling the user why, and the guidance shows after all. Main thread
 * only; times are LVGL ticks.
 */
namespace helix::runout_ownership {

/// Rechecks while the backend is still moving filament after its grace has run out.
inline constexpr uint32_t kBusyRecheckMs = 5000;

/// Record a fault dialog that went on screen now, if @p e is the filament
/// system's own fault. @p dialog is the dialog or panel showing it; while it is on screen
/// the backend keeps the runout surface, whenever it appeared.
void note_fault_dialog(const ErrorEvent& e, lv_obj_t* dialog);

/// As note_fault_dialog(), for an alert raised through the fault notification
/// path under @p title, which tracks its dialogs by title and message.
void note_fault_alert(const ErrorEvent& e, const char* title);

/// Forget the recorded dialog. For tests.
void clear_for_test();

enum class Surface {
    Backend,      ///< The filament system's fault is on screen or appeared since the pause
    AwaitBackend, ///< Ask again in recheck_in_ms()
    Ours,         ///< The grace passed with no fault and nothing moving: show the guidance
};

struct Facts {
    uint32_t now = 0;
    uint32_t grace_ms = 0;
    /// When the pause sample was taken; nullopt when it is of unknown age (it was
    /// first seen in a replayed snapshot).
    std::optional<uint32_t> paused_at;
    std::optional<uint32_t> last_fault_dialog;
    /// The recorded filament-system fault dialog is still on screen.
    bool fault_dialog_visible = false;
    /// The backend is moving filament for this runout itself: an operation in
    /// progress, or an endless-spool backup it swaps to.
    bool backend_resolving = false;
};

[[nodiscard]] Surface decide(const Facts& facts);

/// Milliseconds until decide() may answer differently; meaningful for AwaitBackend.
[[nodiscard]] uint32_t recheck_in_ms(const Facts& facts);

/// The facts as they stand: the recorded fault dialog, the active backend's
/// state and grace, and lv_tick_get(), around the given pause sample time.
[[nodiscard]] Facts current_facts(std::optional<uint32_t> paused_at);

} // namespace helix::runout_ownership

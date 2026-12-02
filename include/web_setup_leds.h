// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "led/led_auto_state.h"
#include "led/led_backend.h"
#include "remote_screen_http_server.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

/// Web Setup's LED settings (docs/devel/plans/2026-12-01-web-setup-phase3-design.md,
/// "Slice 5b"): startup, Automatic LED Control and the macro devices, as Settings > Devices
/// > LED Settings shows them, stored through the functions that page runs.
namespace helix::web_setup {

/// The most macro devices, presets per device, and devices Automatic LED Control applies
/// to, that one POST may carry. A macro field holds what the page's text field holds.
inline constexpr size_t kMaxMacroDevices = 32;
inline constexpr size_t kMaxMacroPresets = 32;
inline constexpr size_t kMaxAutoStrips = 64;
inline constexpr size_t kMaxMacroFieldChars = 63;

/**
 * @brief The LED routes, run on the UI thread (same handoff as the other routes).
 *
 * All or nothing: every part of a POST is checked against what the page offers (its
 * bounds, its lists, the editor's own check of a macro device) before anything is stored.
 * One-deep revert, for the printer it was made on.
 */
class LedsEndpoint {
  public:
    SetupReply handle(SetupRoute route, const std::string& body);
    bool can_revert() const {
        return revert_.has_value();
    }
    /// Drops the pending revert: the server stopped, the printer changed, or every paired
    /// browser was forgotten.
    void forget_revert() {
        revert_.reset();
    }

  private:
    SetupReply get() const;
    SetupReply apply(const std::string& body);
    SetupReply revert();

    struct Revert {
        std::string printer;
        std::optional<bool> on_at_start;
        std::optional<int> startup_brightness;
        std::optional<bool> auto_enabled;
        std::optional<std::vector<std::string>> auto_strips;
        std::map<std::string, led::LedStateAction> mappings; ///< state -> action before
        std::optional<std::vector<led::LedMacroInfo>> macro_devices;
        /// What the POST left in each part it touched, by part name ("startup.on",
        /// "auto.states.idle", ...): a part the screen changed since is not put back.
        std::map<std::string, std::string> after;
    };
    std::optional<Revert> revert_;
};

} // namespace helix::web_setup

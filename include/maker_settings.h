// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Settings that exist only on one maker's firmware.
//
// This module is the ONLY place that knows which makers have such settings, how to
// recognize their firmware, and how each setting is read and changed. Settings > System
// draws whatever section_for() returns and never names a maker.
//
// Every row looks at the machine HelixScreen runs on, never at the printer it is
// connected to: a tablet showing that printer offers nothing.
//
// Adding a maker's setting means adding to the table in maker_settings.cpp.

#include "ams_types.h"
#include "board_identity.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix::maker_settings {

/// The machine HelixScreen runs on, as the table's rows look at it.
struct Host {
    board::Board board = board::Board::Generic;
    std::string root;         ///< prefix of every path a row probes; "" is this machine
    std::string install_root; ///< the running install, or "" when there is none
    /// --test: a switch keeps its state in memory and nothing on this machine changes.
    bool simulated = false;
};

/// This machine, or under --test the one HELIX_MOCK_MAKER_HOST names.
Host current_host();

/// The question asked before a setting is applied.
struct Confirm {
    std::string title;
    std::string message;
    std::string button;
};

/// One setting: what it looks like, and how to read and change it. Every text is
/// translated when section_for() builds it, except the action's label and description,
/// which the row translates.
struct Setting {
    /// A TOGGLE or a BUTTON; `id` names the row, `description` is the help line.
    printer::DeviceAction action;

    /// Why it cannot be changed now, or "" to go ahead. Asked on the tap, and again
    /// after the confirmation. Main thread.
    std::function<std::string(bool job_state_known, bool job_active)> refusal;

    std::optional<Confirm> confirm;

    /// TOGGLE only: whether it is on now, read from the machine and not from what was
    /// asked for. Cheap enough for the main thread.
    std::function<bool()> read;

    /// Make the change: @p on is the switch's new position, true for a button.
    /// @p progress shows a line to the user. Returns why it failed, or "" once the
    /// change is proven. Blocking, on a worker thread.
    std::function<std::string(bool on, const std::function<void(const std::string&)>& progress)>
        apply;
};

/// What one maker's firmware offers.
struct Section {
    std::string title; ///< the maker's name, as a settings group header shows it
    std::vector<Setting> settings;
};

/// The section for @p host, or nullopt when its firmware has nothing to offer.
/// Main thread.
std::optional<Section> section_for(const Host& host);

} // namespace helix::maker_settings

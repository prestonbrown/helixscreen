// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "board_fingerprint.h"
#include "json_fwd.h"

#include <optional>
#include <string>

/**
 * @file belt_pluck_gate.h
 * @brief Whether this board can afford Belt Tension's pluck mode
 *
 * Measured, never guessed from specs, as the screensavers are: one pluck read is timed
 * on the board (BeltPluckController, on the stream's thread) and judged against a
 * budget that shrinks with the cores, so a single-core board keeps its UI. The time is
 * stored per board fingerprint and app version; a board found too slow shows why on
 * the Start screen from then on, and another board or version measures again.
 */

namespace helix {
class Config;
}

namespace helix::ui {

/// "/calibration/belt_pluck_read": {"read_ms", "board", "version"}.
inline constexpr const char* kPluckReadPath = "/calibration/belt_pluck_read";

/// A plucked belt is read about this often while the user plucks.
inline constexpr double kPluckEveryS = 1.5;

/// The longest one pluck read may take here: the share of one core a background job
/// may use on this board (saver_budget_share, not printing: the gate refuses a print)
/// over one pluck every kPluckEveryS, and never over calibration::kMaxReadMs. One core
/// allows 150 ms, two or more cores 250 ms.
double pluck_read_budget_ms(int cores, bool efficiency_cores_only);

/// A read that took longer than the budget. A non-positive time is no measurement.
bool pluck_read_too_slow(double read_ms, double budget_ms);

/// One board's measured read.
struct PluckReadEntry {
    double read_ms = 0.0;
    std::string board;
    std::string version;
};

/// The entry at @p node, or nullopt unless it is an object with a positive number
/// "read_ms" and string "board" and "version".
std::optional<PluckReadEntry> parse_pluck_read(const nlohmann::json* node);
nlohmann::json pluck_read_json(const PluckReadEntry& entry);

/// The stored read time when it was measured under @p key, else 0.
double stored_pluck_read_ms(const helix::Config& config, const MeasurementKey& key);
/// Writes the entry and saves the config file.
void save_pluck_read(helix::Config& config, const PluckReadEntry& entry);

/// This board's fingerprint and the running version. Main thread; computed once.
const MeasurementKey& pluck_measurement_key();

} // namespace helix::ui

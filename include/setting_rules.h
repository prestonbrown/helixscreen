// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What each setting HelixScreen changes means to Klipper: the config edits that keep it,
// the command that makes it effective now, and where the printer reports it afterwards.
// Pure functions returning a SettingChange for settings_apply::SettingApplier. A setting
// with no live command returns a change without one, and the applier restarts Klipper.

#include "calibration_types.h"
#include "nozzle_size.h"
#include "pa_model.h"
#include "setting_apply.h"

#include <optional>
#include <string>
#include <vector>

namespace helix::settings_apply::rules {

/// Linear pressure advance @p k on @p extruder (a config section and a status object
/// of that name). The file and the command carry the same clamped, formatted value.
[[nodiscard]] SettingChange pressure_advance(const std::string& extruder, float k);

/// A nonlinear model on @p extruder (Kalico): the model's keys in the extruder section,
/// the plain `pressure_advance` commented out, and the model's own command.
[[nodiscard]] SettingChange nonlinear_pressure_advance(const std::string& extruder,
                                                       const pa::NonlinearValues& values);

/// The measured @p rotation_distance of @p extruder. Its command answers only on the
/// console, so there is no readback: unless @p command_known (the printer has answered the
/// command's query form), the value is saved for the next restart.
[[nodiscard]] SettingChange rotation_distance(const std::string& extruder, double rotation_distance,
                                              bool command_known);

/// @p extruder's gearing and the rotation distance measured for it, which only a restart
/// loads. An empty @p gear_ratio ("50:17") comments the key out.
[[nodiscard]] SettingChange extruder_gearing(const std::string& extruder, double rotation_distance,
                                             const std::string& gear_ratio);

/// The input shaper for @p edits, one `shaper_type_<axis>` or `shaper_freq_<axis>` edit
/// per key. The command exists only while the config already has an `[input_shaper]`
/// section (@p section_configured); a printer without one restarts to load it. Klipper
/// reports no shaper back, so there is no readback.
[[nodiscard]] SettingChange input_shaper(const std::vector<system::ConfigEdit>& edits,
                                         bool section_configured);

/// A nozzle size @p plan that edits the config. nullopt for a plan that does not
/// (a command alone, a vendor call, a refusal): those are not saved by this layer.
[[nodiscard]] std::optional<SettingChange> nozzle_size(const nozzle_size::ChangePlan& plan);

/// The shaper those @p edits set, in the shape the shaper readers use. Over @p base when
/// given: an edit of one axis leaves the other axis and the damping ratios as they were.
[[nodiscard]] InputShaperConfig
shaper_config_from_edits(const std::vector<system::ConfigEdit>& edits,
                         const InputShaperConfig* base = nullptr);

/// A change only a restart applies: @p edits to @p section, then RESTART, with @p expected
/// read back from configfile.settings once Klipper is up.
[[nodiscard]] SettingChange restart_only(const std::string& section,
                                         std::vector<system::ConfigEdit> edits,
                                         std::vector<system::ExpectedSetting> expected = {});

} // namespace helix::settings_apply::rules

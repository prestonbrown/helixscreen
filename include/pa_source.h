// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Where the extruder's current pressure advance came from. A label is claimed only by a K that
// equals the live one, so a value changed by hand (or by another screen) never wears a source
// it does not have.
#pragma once

#include <optional>
#include <string>

namespace helix::pa_source {

enum class Kind { PrintFile, Lane, Filament, Material, Config, ByHand, Unknown };

/// Ks within this of each other are the same K (one step of the editor's last digit is 1e-4).
inline constexpr float kSameK = 5e-5f;

struct Inputs {
    float live_k = 0.0f;
    bool printing = false;
    /// The running job's analysis says the file sets pressure advance itself. Unset: not known.
    std::optional<bool> job_sets_pa;
    std::optional<float> lane_k;
    std::string lane_label; ///< what the backend calls the lane: "Lane 2", "T1"
    std::optional<float> filament_k;
    std::optional<float> material_k;
    std::string material;          ///< "PLA"
    std::optional<float> config_k; ///< unset: the config has not been read
};

struct Source {
    Kind kind = Kind::Unknown;
    std::string name; ///< the lane label or the material, for those kinds
};

/// The first source in the order file > lane > filament > material > config whose K is the live
/// K; the print file claims the K whenever a job that sets pressure advance is printing.
/// ByHand is what is left when the config's K and, in a print, the file's are known not to be
/// it. Without them (the K-Touch firmware reads neither) the source is Unknown.
[[nodiscard]] Source classify(const Inputs& in);

/// The line under the value: "From the print file", "From Lane 2", "From the filament",
/// "From PLA", "Printer default", "Set by hand"; empty for Unknown.
[[nodiscard]] std::string source_label(const Source& source);

} // namespace helix::pa_source

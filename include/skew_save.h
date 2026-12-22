// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Keeping a measured XY skew on a Klipper printer: a `helixscreen` skew profile, and one
// line each in the start, end and cancel macros so correction is on only while printing.
//
// Everything here is worked out from config text the caller read, so the screen can show
// each change before it is made; settings_apply::SettingApplier writes it, through
// as_change(). No LVGL, no network.

#include "ams_skew_support.h"
#include "klipper_config_editor.h"
#include "setting_apply.h"
#include "tuning_test_print.h"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace helix::skew_save {

inline constexpr const char* kProfileName = "helixscreen";
inline constexpr const char* kProfileSection = "skew_correction helixscreen";
inline constexpr const char* kLoadLine = "SKEW_PROFILE LOAD=helixscreen";
inline constexpr const char* kClearLine = "SET_SKEW CLEAR=1";
/// An all-zero profile, loaded in place of kClearLine when a filament system switches
/// correction off around its own moves: it restores whichever profile Klipper last loaded,
/// by name, and SET_SKEW CLEAR=1 leaves that name on kProfileName.
inline constexpr const char* kOffProfileSection = "skew_correction helixscreen_off";
inline constexpr const char* kOffLine = "SKEW_PROFILE LOAD=helixscreen_off";
/// Ends every macro line written here; Klipper cuts it off, and removal looks for it.
inline constexpr const char* kLineMark = "  # HelixScreen skew correction";
/// A skew past this (5 mm per 100 mm) is a mistake in the readings, not a printer.
inline constexpr double kMaxSkew = 0.05;

/// The printer's config as it was read.
struct PrinterConfig {
    std::map<std::string, std::string> files; ///< path under the config root -> content
    std::set<std::string> read_only;          ///< paths Moonraker will not write
    /// The macros Klipper has loaded (PrinterDiscovery::macros()). One that is loaded and
    /// defined in none of @c files comes from outside the config folder.
    std::vector<std::string> loaded_macros;
    bool save_config_pending = false; ///< configfile.save_config_pending
};

struct BedLimits {
    tuning::PrintArea bed;  ///< the printable area
    tuning::PrintArea axes; ///< toolhead axis_minimum/maximum
};

/// How far the printable corners, run through Klipper's correction, land past the X axis.
struct CornerFit {
    double missing_low_mm = 0.0;  ///< past axis_minimum
    double missing_high_mm = 0.0; ///< past axis_maximum
    [[nodiscard]] bool fits() const {
        return missing_low_mm <= 0.0 && missing_high_mm <= 0.0;
    }
};

[[nodiscard]] CornerFit corners_fit(double skew, const BedLimits& limits);

enum class Refusal {
    None,
    ImplausibleSkew,
    UnsavedResults, ///< staged SAVE_CONFIG values, which the restart would drop
    FilamentSystem, ///< a filament system that may not cope with skew
    NoConfig,       ///< printer.cfg is not among the files
    NoStartMacro,
    NoEndMacro,
    NoCancelMacro,
    NotEditable, ///< what has to change is read-only or outside the config folder
    Conflict,    ///< the macros already load or set a skew of their own
};

/// A line the user can add themselves when the screen cannot.
struct HandLine {
    std::string macro;
    std::string line;
    bool at_top = false; ///< ahead of the macro's first line; else before it starts printing
};

/// One macro line added or removed, with its neighbors for the preview.
struct MacroEdit {
    std::string macro; ///< uppercased
    std::string file;
    std::string line;      ///< as written, without indentation
    std::string replaces;  ///< the line it takes the place of; empty for a plain add
    int line_number = 0;   ///< 1-based: in the new file when adding, in the old when removing
    bool at_start = false; ///< the first line of the macro's gcode
    bool at_end = false;   ///< the last
    std::string previous;  ///< the line above, trimmed
    std::string next;      ///< the line below, trimmed
    bool removed = false;
};

/// An option of the config set or restored.
struct ValueEdit {
    std::string file;
    std::string section;
    std::string key;
    std::string from; ///< empty when the option is new
    std::string to;
};

struct Plan {
    std::vector<system::FileRewrite> files; ///< empty: the config already reads this way
    std::vector<ValueEdit> values;
    std::vector<MacroEdit> macros;
    std::vector<std::string> sections_added;
    std::vector<std::string> sections_removed;
    std::vector<std::string> lines_added;   ///< to printer.cfg outside the macros, blanks left out
    std::vector<std::string> lines_removed; ///< the same, on removal
    std::string start_macro;                ///< empty on removal
    std::string end_macro;
    std::string cancel_macro;
    /// Start and end macros besides the chosen ones that nothing calls: a slicer using
    /// one of these gets no line.
    std::vector<std::string> other_macros;
    CornerFit fit;
    std::optional<double> skew; ///< what the profile will hold; unset on removal
    [[nodiscard]] bool needs_restart() const {
        return !files.empty();
    }
};

struct Outcome {
    std::optional<Plan> plan;
    Refusal refusal = Refusal::None;
    std::string detail; ///< untranslated: the macro, file or line the refusal is about
    std::vector<HandLine> by_hand;
    /// The config text @c by_hand needs: without its sections the lines load nothing.
    std::vector<std::string> by_hand_config;
};

/// What saving @p skew (Klipper's xy_skew) changes. @p filament holds one answer per
/// filament system, a default SkewSupport for a backend without ISkewSupport:
/// none at all leaves only the corners to check. The corner check is
/// reported in Plan::fit and refuses nothing.
[[nodiscard]] Outcome plan(const PrinterConfig& config, double skew, const BedLimits& limits,
                           const std::vector<ams::SkewSupport>& filament);

/// The printer.cfg lines that define correction and the `helixscreen` profile holding
/// @p skew, each section led by a blank line. @p bare adds [skew_correction], @p profile the
/// profile; an axis named in @p autosaved is left to the SAVE_CONFIG block.
[[nodiscard]] std::vector<std::string> section_lines(double skew, bool bare = true,
                                                     bool profile = true,
                                                     const std::set<std::string>& autosaved = {});

/// The skew @p config holds saved: the `helixscreen` profile's xy_skew, once a macro line
/// written here loads it. nullopt otherwise.
[[nodiscard]] std::optional<double> saved_skew(const PrinterConfig& config);

/// What taking it out again changes: the marked macro lines, the sections written here and
/// any filament system option changed for it.
[[nodiscard]] Outcome remove(const PrinterConfig& config);

/// @p plan as the change SettingApplier applies. Only for a plan that needs_restart().
[[nodiscard]] settings_apply::SettingChange as_change(const Plan& plan);

} // namespace helix::skew_save

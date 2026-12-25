// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The build plate on the printer against the one a file was sliced for: what
// the slicer wrote (OrcaSlicer and its family), whether the bed temperatures
// differ, and whether the file's own temperatures can be changed safely.
// Pure: no LVGL objects, no subjects, no I/O. docs/devel/PRINT_START_INTEGRATION.md,
// "Build plate".

#include "macro_param_cache.h"

#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace helix::build_plate {

/// The setting's stored values, and the order of its dropdown.
enum class Plate {
    NotSet = 0,
    SmoothPei,
    TexturedPei,
    SmoothCool,
    TexturedCool,
    SuperTack,
    Engineering,
};
inline constexpr size_t kPlateCount = 7;

/// The plate's name in running text, translated: "Smooth PEI Plate".
[[nodiscard]] std::string plate_name(Plate plate);
/// The same without the word plate, for a button: "Smooth PEI".
[[nodiscard]] std::string plate_short_name(Plate plate);

/// The plate OrcaSlicer calls @p slicer_name ("High Temp Plate"); nullopt for
/// one this list does not hold.
[[nodiscard]] std::optional<Plate> plate_from_slicer(std::string_view slicer_name);

/// Bed targets in degrees C: the first layer, and every layer after it.
struct BedTemps {
    double first = 0.0;
    double rest = 0.0;
    bool operator==(const BedTemps& o) const {
        return first == o.first && rest == o.rest;
    }
};

/// What a file's settings block says about plates.
struct FilePlate {
    std::string slicer_name; ///< `curr_bed_type` as written
    /// `support_multi_bed_types` is on. When it is off the slicer still writes a
    /// plate, which is only its default and says nothing about this file.
    bool chosen = false;
    struct PerFilament {
        std::vector<double> first; ///< 0 where the slicer wrote none
        std::vector<double> rest;
    };
    std::array<PerFilament, kPlateCount> temps; ///< by Plate

    [[nodiscard]] bool known() const {
        return chosen && !slicer_name.empty();
    }
};

/// Take one `key = value` of a slicer's settings block into @p file; false when
/// the key says nothing about plates. @p key is lower-case.
bool read_plate_setting(FilePlate& file, std::string_view key, std::string_view value);

/// One G-code line that names the bed, from the plugin's whole-file read.
struct BedLine {
    size_t line_number = 0; ///< 1-based
    std::string text;       ///< the whole line as the file has it
    int layer = 0;          ///< the layer it is in, 0 ahead of the first
};

/// Every line of a file that names the bed, and every command the file runs.
struct BedScan {
    bool complete = false; ///< the plugin could report all of them
    int layer_count = 0;
    std::vector<BedLine> lines;
    std::set<std::string> commands; ///< upper-case command words
};

/// @p edited with its bed target changed to @p to. @p recorded is the same line
/// as the file has it and says which parameter that is: it must set one bed
/// target, @p from, and @p edited must still carry that parameter once with that
/// value. nullopt otherwise. Pass one line twice where nothing else edits it.
[[nodiscard]] std::optional<std::string>
with_bed_target(const std::string& recorded, const std::string& edited, double from, double to);

/// One line whose bed target changes.
struct BedEdit {
    size_t line_number = 0;
    std::string text; ///< the line as the file has it
    double from = 0.0;
    double to = 0.0;
};

/// A change of a file's bed temperatures that covers every line setting them.
struct BedChange {
    BedTemps temps;
    std::vector<BedEdit> edits;
};

/// Whether this start can carry edits of its file.
enum class EditRoute {
    Plugin,        ///< the plugin edits the file and starts the copy
    PluginMissing, ///< it could, were the HelixPrint plugin installed
    StillReading,  ///< it can once it has read the file
    None,          ///< no edit reaches this file or this start
};

struct Inputs {
    FilePlate file;
    Plate on_printer = Plate::NotSet;
    std::set<int> tools_used; ///< empty when unknown: every filament then counts
    /// The rest decides only whether the temperatures can be changed.
    std::optional<BedScan> scan; ///< unset without the plugin's record
    EditRoute edit_route = EditRoute::None;
    bool remap_rewrites_file = false;
    std::optional<double> max_bed_temp;
    std::function<MacroBedUse(const std::string& command)> macro_use;
};

/// Why no change is offered, as far as the user is told.
enum class NoChange {
    Other,           ///< nothing worth naming
    MacroBed,        ///< Check::macro sets, or may set, a bed temperature of its own
    Mapping,         ///< the filament mapping already rewrites the file
    FilamentsDiffer, ///< the filaments used need different bed temperatures
    BedLimit,        ///< past the bed's maximum
    PluginMissing,   ///< it could, were the HelixPrint plugin installed
    StillReading,    ///< it can once the plugin has read the file
};

struct Check {
    bool other_plate = false;  ///< the file is for another plate than the one set
    bool temps_differ = false; ///< and its bed temperatures are not that plate's
    std::optional<Plate> file_plate;
    std::string file_plate_name; ///< for the user
    Plate on_printer = Plate::NotSet;
    std::optional<BedTemps> sliced;  ///< the file's own, when its filaments agree
    std::optional<BedTemps> wanted;  ///< the file's for the plate on the printer, when believable
    std::optional<BedChange> change; ///< set only when every check passed
    std::string no_change_reason;    ///< for the log, when change is unset
    /// PluginMissing and StillReading only where nothing else is known to stand
    /// in the way.
    NoChange why = NoChange::Other;
    std::string macro; ///< the command MacroBed names, upper-case
};

/// Compare the file's plate with the printer's. Every field stays at its default
/// while no plate is set or the file names none.
[[nodiscard]] Check check(const Inputs& in);

/// "Sliced for Smooth PEI Plate. Textured PEI Plate is on the printer.", translated.
[[nodiscard]] std::string mismatch_text(const Check& check);

} // namespace helix::build_plate

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Reading macros out of a printer's config and describing one line added to or removed from
// one. Shared by every feature that edits a macro from the screen (skew correction, the
// start macro's material offset call); each decides its own place and wording.
//
// Pure text work on the files the caller read. No LVGL, no network.

#include "klipper_config_editor.h"

#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace helix::macro_edit {

/// The printer's config as it was read.
struct PrinterConfig {
    std::map<std::string, std::string> files; ///< path under the config root -> content
    std::set<std::string> read_only;          ///< paths Moonraker will not write
    /// The macros Klipper has loaded (PrinterDiscovery::macros()). One that is loaded and
    /// defined in none of @c files comes from outside the config folder.
    std::vector<std::string> loaded_macros;
    bool save_config_pending = false; ///< configfile.save_config_pending
    bool write_refused = false; ///< the firmware supervising the printer refuses config writes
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

[[nodiscard]] std::string upper(std::string text);
[[nodiscard]] std::string trimmed(std::string_view text);
[[nodiscard]] std::vector<std::string> split(const std::string& content);

/// A config line as Klipper reads it: everything from a '#' is gone, and a ';' comment is
/// no command either.
[[nodiscard]] std::string code_of(std::string_view line);

struct Command {
    std::string name; ///< uppercased; empty for a blank or template-only line
    std::vector<std::string> params;
    int depth_change = 0; ///< Jinja blocks opened less those closed
    std::string text;     ///< the line's G-code with single spaces
};

[[nodiscard]] Command read_command(std::string_view line);

/// What running a line does, itself or through the macros it calls.
struct Traits {
    bool prepares = false; ///< homes, levels or waits for heat
    bool prints = false;   ///< extrudes while moving in XY
    bool moves = false;
    bool levels = false;          ///< homes, levels or probes
    bool clears_mesh = false;     ///< BED_MESH_CLEAR
    bool fresh_mesh = false;      ///< measures a new bed mesh
    bool stored_mesh = false;     ///< loads a stored bed mesh
    bool sets_z_offset = false;   ///< SET_GCODE_OFFSET with a Z or Z_ADJUST value
    bool own_z_offset = false;    ///< ... that is not a literal zero: an offset a later reset loses
    std::set<std::string> called; ///< every command run, uppercased, callees included
    std::set<std::string> saved;  ///< SAVE_GCODE_STATE names
    std::set<std::string> restored; ///< RESTORE_GCODE_STATE names
    void add(const Traits& o);
};

struct Macro {
    std::string name; ///< uppercased
    std::string section;
    std::string file;
    system::ConfigKey gcode; ///< line numbers within @c file
};

using Macros = std::map<std::string, Macro>;

/// Every macro's effective gcode: the last definition Klipper reads wins.
[[nodiscard]] Macros read_macros(const std::map<std::string, std::string>& files);

/// A macro's gcode, one entry per file line, the key's own line first.
struct Body {
    struct Line {
        int index = 0; ///< in the file
        int depth = 0; ///< Jinja blocks open when it starts
        Command command;
        std::string raw;
    };
    std::vector<Line> lines;
    bool balanced = true;
};

[[nodiscard]] Body read_body(const std::map<std::string, std::string>& files, const Macro& macro);

[[nodiscard]] Traits traits_of(const std::map<std::string, std::string>& files,
                               const Macros& macros, const Command& command,
                               std::set<std::string>& visiting);

/// Whether @p from's gcode has a line that runs @p name.
[[nodiscard]] bool calls(const std::map<std::string, std::string>& files, const Macro& from,
                         const std::string& name);

/// The macro a slicer calls among @p names: one none of the others calls, a public name
/// before a hidden one. "" when the printer has none. The rest nothing calls go to
/// @p others.
[[nodiscard]] std::string pick_macro(const PrinterConfig& config, const Macros& macros,
                                     const std::vector<std::string>& names,
                                     std::vector<std::string>& others);

/// The files of @p after that differ from @p before, as the rewrites SettingApplier writes.
[[nodiscard]] std::vector<system::FileRewrite>
rewrites(const std::map<std::string, std::string>& before,
         const std::map<std::string, std::string>& after);

/// The macro whose gcode holds line @p index of @p file; empty for none.
[[nodiscard]] std::string macro_at(const Macros& macros, const std::string& file, int index);

/// Line @p index of @p lines as an edit of @p macro, with its neighbors.
[[nodiscard]] MacroEdit describe(const std::vector<std::string>& lines, const Macros& macros,
                                 const std::string& macro, const std::string& file, int index,
                                 bool removed);

/// Whether the firmware keeps @p path and puts it back at its next update, so an edit made
/// there is lost. Decided from the config alone: the file sits in a folder named for being
/// read-only (`klipper-readonly/`), or its first comment block (`#` or `;`) says that edits
/// are lost or that the file is read-only. printer.cfg never counts: its header is the
/// user's own. A printer's name never counts.
[[nodiscard]] bool managed_by_firmware(const std::string& path, const std::string& content);

} // namespace helix::macro_edit

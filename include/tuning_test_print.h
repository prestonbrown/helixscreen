// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The test-print plumbing every by-eye tuning routine shares: how the print
// starts and ends on this printer, where on the bed it may go, how fast it may
// extrude, and which uploaded files are a tuner's own. Nothing here knows what
// is being tuned. Pure: no LVGL, no network.

#include "macro_params.h"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix::tuning {

/// The file the pressure advance tuner uploads and prints its tower from.
inline constexpr const char* kPaTowerFile = "helix_pa_tuning.gcode";
/// The print_stats filename the firmware's own PA tower (PRINT_PA_TOWER) prints under.
inline constexpr const char* kFirmwarePaTowerPrintName = "PA tower";
/// The prefix of every file the First-Layer Coach uploads.
inline constexpr const char* kFirstLayerCoachFilePrefix = "helix_first_layer_coach";
/// The prefix of the file the skew calibration uploads.
inline constexpr const char* kSkewRingFilePrefix = "helix_skew_ring";
/// The prefix of the file the max flow test uploads.
inline constexpr const char* kMaxFlowTestFilePrefix = "helix_max_flow_test";
/// The prefix of the file the wall speed test uploads.
inline constexpr const char* kWallSpeedTestFilePrefix = "helix_wall_speed_test";
/// The prefix of the file the pressure advance pattern uploads.
inline constexpr const char* kPaPatternFilePrefix = "helix_pressure_advance_test";

/// Whether @p filename is a test print one of the tuners prints. The tuner
/// shows that print's end itself, so the ordinary completion alert stays out of
/// it. A staged copy whose name wraps the uploaded file's still counts.
bool is_tuner_print(std::string_view filename);

/// What a start macro's parameter is filled with.
enum class StartArg {
    Bed,
    Nozzle,
    Chamber, ///< always 0: a test print heats no chamber
    Material,
    Tool, ///< the 0-based tool (T<n>) the print starts with
};

struct StartParam {
    std::string name; ///< as the macro reads it, upper-case
    StartArg arg = StartArg::Bed;
    /// The macro fails or picks something else without it, so it goes even when its
    /// value is only a guess (tool 0).
    bool required = false;
};

/// The commands of a test print as a printer's database entry states them: one or more
/// lines each, empty when unset. Placeholders: {nozzle_temp} {bed_temp} {chamber_temp}
/// {tool} {material}, and {x_min} {x_max} {y_min} {y_max} for the area the print covers.
struct PrintCommands {
    std::string start;
    std::string filament_change;
    std::string end;
};

/// What a printer's database entry says about its test prints ("test_print").
struct TestPrintEntry {
    PrintCommands commands;
    /// Whether "Confirm test prints" starts out on; nullopt leaves it on.
    std::optional<bool> confirm;
};

/// How the test print starts, changes filament and ends on this printer. Its own start
/// macro, when it has one, homes, levels and primes the way every sliced file does;
/// without one the file homes and heats by itself.
struct MachineMacros {
    std::string start;                    ///< empty: plain G28 and heat
    std::vector<StartParam> start_params; ///< what the call passes, in order
    std::string end;                      ///< empty: plain cooldown
    /// Commands that take the place of the macros, each where it is set.
    PrintCommands commands;
    /// The first parameter a macro cannot run without and no test print can fill, and the
    /// macro that needs it. Both empty when the print can start.
    std::string unfilled_macro;
    std::string unfilled_param;
    /// The start macro is known not to home, so the print homes before calling it.
    bool home_before_start = false;

    [[nodiscard]] bool start_takes(StartArg arg) const;
};

/// The parameters a macro takes (upper-case names, with any |default), or
/// nullopt when the printer has no macro of that name.
using MacroParamsLookup =
    std::function<std::optional<std::vector<MacroParam>>(const std::string& name)>;

/// The first start and end macros the printer defines, in candidate order, what the
/// start call passes, and what neither can run without.
MachineMacros pick_machine_macros(const std::vector<std::string>& start_candidates,
                                  const std::vector<std::string>& end_candidates,
                                  const MacroParamsLookup& params_of);

/// The one place that decides how a test print starts, changes filament and ends: what the
/// printer's database entry states (@p entry), then its own macros, then homing and heating.
/// Each command is decided on its own, so an entry may state only one.
MachineMacros choose_print_commands(const PrintCommands& entry,
                                    const std::vector<std::string>& start_candidates,
                                    const std::vector<std::string>& end_candidates,
                                    const MacroParamsLookup& params_of);

/// The first `{...}` in @p commands that is no placeholder, with its braces; empty when
/// every one is known.
std::string unknown_placeholder(const PrintCommands& commands);

/// Where on the bed the test print and its prime line may go, gcode space.
struct PrintArea {
    float x_min = 0.0f;
    float x_max = 0.0f;
    float y_min = 0.0f;
    float y_max = 0.0f;
};

/// What the printer says about its printable area.
struct AreaSources {
    /// toolhead axis_minimum/maximum, gcode space. Required.
    bool has_axes = false;
    float axis_x_min = 0.0f, axis_x_max = 0.0f, axis_y_min = 0.0f, axis_y_max = 0.0f;
    /// [bed_mesh] mesh_min/mesh_max, gcode space: the plate itself, where a
    /// negative position_min reaches a purge bucket or brush beyond it.
    bool has_plate = false;
    float plate_x_min = 0.0f, plate_x_max = 0.0f, plate_y_min = 0.0f, plate_y_max = 0.0f;
    /// A round bed (delta): the axes are the circumscribed square.
    bool round_bed = false;
};

/// The rectangle the test print may use: the plate within the axes; on a round
/// bed the square inscribed in the axes' circle. nullopt without axes.
std::optional<PrintArea> printable_area(const AreaSources& src);

/// What readies and releases the machine for a test print, whatever it tunes.
struct MachineSetup {
    int nozzle_temp = 210;
    int bed_temp = 60;
    /// Waiting for the heat of a bed the printer does not have stops the job.
    bool heated_bed = true;
    /// Tool to select before printing; -1 prints with whatever is mounted.
    /// Only a printer with several physical extruders gets one: an AMS lane
    /// is not a tool to mount here.
    int tool = -1;
    /// The command that mounts @c tool's head (AmsBackend::head_select_gcode()),
    /// sent once the nozzle is hot. Empty sends none.
    std::string select_head_gcode;
    /// Klipper object of the heater of the nozzle the test prints with.
    std::string heater = "extruder";
    MachineMacros macros;
    std::string material;
    /// The tool (T<n>) whose filament the print starts with, or -1 when nothing says.
    int start_tool = -1;
    /// How much filament goes down for each line, 1 being the line's own volume
    /// (helix::flow_ratio::ratio_for()). Every extrusion of a test print carries it.
    double flow_ratio = 1.0;
    /// The rectangle the print stays inside, for commands that ask for it.
    PrintArea covers;
    /// The start macro always pushes filament out itself (MacroParamCache::macro_purges()).
    bool start_purges = false;
};

/// The start macro call with what it accepts, e.g.
/// "PRINT_START BED_TEMP=60 EXTRUDER_TEMP=210 MATERIAL=PLA". Empty without a start macro.
/// A material that is empty or holds a character a gcode parameter cannot carry is left out,
/// and so is an unknown tool the macro has a default for.
std::string start_macro_call(const MachineSetup& m);

/// The lines that change to @p tool's filament and wait until the nozzle is at the print's
/// temperature again, at 100% speed and flow whatever the change left.
std::vector<std::string> filament_change_lines(const MachineSetup& m, int tool);

/// The part fan a test print runs at: an enclosure material warps under a full one.
[[nodiscard]] int fan_percent_for(const std::string& material);

/// The lines that ready the machine for a test print: heat, home or run the
/// start macro, wait for temperature, mount the head, put the speed and flow
/// factors at 100%. A generated test print opens with them; a print the firmware
/// generates sends them first.
std::vector<std::string> machine_ready_lines(const MachineSetup& m);

/// How a test print's job ended, which decides what its finish may send.
enum class JobEnd {
    /// The print ran to its end: the machine is hot and where the print left it.
    Completed,
    /// Canceled, refused or lost: the firmware's cancel path has already run the
    /// end of the print and turned the heaters off, so the nozzle may be cold.
    Stopped,
};

/// The lines that end a test print. Completed: the end macro or a lift, then
/// heaters and fan off. Stopped: heaters off only, since an end macro
/// that retracts fails on a cold nozzle.
std::vector<std::string> machine_finish_lines(const MachineSetup& m,
                                              JobEnd end = JobEnd::Completed);

/// The line width a test print extrudes at: the usual slicer default for a nozzle.
[[nodiscard]] double line_width_mm(float nozzle_diameter_mm);

/// Filament length per mm of travel for a line of width @p w and height @p h at
/// @p flow_ratio.
[[nodiscard]] double e_per_mm(double w, double h, double filament_diameter_mm, double flow_ratio);

/// Seconds to extrude or travel @p length_mm at @p speed_mm_s, at least 1 mm/s.
[[nodiscard]] double move_seconds(double length_mm, double speed_mm_s);

/// Lowers @p speed_mm_s, in whole mm/s, until a line @p line_width_mm wide and
/// @p layer_mm tall at that speed and @p flow_ratio fits @p max_flow_mm3_s. Nothing changes while
/// the limit is unknown (0 or less), and a speed the limit would take under
/// 1 mm/s stays as it is. @return true when the speed was lowered.
bool hold_speed_to_flow(float& speed_mm_s, float max_flow_mm3_s, float layer_mm,
                        float line_width_mm, double flow_ratio);

/// The prime line's speed before any flow limit, mm/s.
inline constexpr float kPrimeSpeedMmS = 20.0f;

/// The prime line's width as a multiple of the test print's line width.
inline constexpr double kPrimeWidthFactor = 1.5;

/// Retraction after the prime line, mm; the print undoes it before its first
/// extrusion.
inline constexpr double kPrimeRetractMm = 0.8;

/// The prime line along the front edge of @p bed, clear of a test print
/// centered on it: lift, travel, draw, retract and lift off. The nozzle is left
/// kPrimeRetractMm retracted. The line prints kPrimeSpeedMmS, lowered (whole
/// mm/s) until its flow fits @p max_flow_mm3_s; 0 leaves the speed alone. It extrudes at
/// @p flow_ratio like the print it starts.
std::vector<std::string> prime_line_lines(const PrintArea& bed, float first_layer_mm,
                                          double line_width_mm, float filament_diameter_mm,
                                          float max_flow_mm3_s, double flow_ratio);

/// Whether the print draws a prime line: not behind a start macro that purges, unless the print
/// then mounts a head or changes to @p filament_tool, and the macro was not told of it.
[[nodiscard]] bool draws_prime(const MachineSetup& m, std::optional<int> filament_tool = {});

/// About how long the prime line of such a print takes.
[[nodiscard]] double prime_seconds(const MachineSetup& m, std::optional<int> filament_tool = {});

/// What a test print's file opens with, beyond the machine it prints on.
struct PrintOpening {
    std::string title;              ///< after "generated by HelixScreen"
    std::vector<std::string> notes; ///< comment lines under the title
    int seconds = 0;
    int layers = 1;
    double layer_mm = 0.2;
    double first_layer_mm = 0.2;
    double height_mm = 0.2;
    double filament_mm = 0.0;
    PrintArea area; ///< where the prime line may go
    double line_width_mm = 0.45;
    float filament_diameter_mm = 1.75f;
    float max_flow_mm3_s = 0.0f; ///< the prime line's; 0: unknown
    /// The tool (T<n>) whose filament starts the print; nullopt prints what is loaded. With one,
    /// the caller ends the file with toolpath::tool_usage().
    std::optional<int> filament_tool;
    bool prime_fits = true;            ///< false: the part takes the prime line's room
    std::vector<std::string> on_file;  ///< before the machine starts
    std::vector<std::string> on_ready; ///< once it is ready, before the prime line
};

struct OpenedPrint {
    std::vector<std::string> lines;
    /// A prime line was drawn: the nozzle is kPrimeRetractMm retracted, which the print undoes
    /// before its first extrusion. Else it is lifted, wherever the start macro left it.
    bool retracted = false;
};

/// The start of every test print file, up to its part: what the file says about itself, the
/// machine made ready, the filament picked, absolute moves with relative extrusion, fan off and
/// the prime line.
[[nodiscard]] OpenedPrint open_test_print(const MachineSetup& m, const PrintOpening& o);

} // namespace helix::tuning

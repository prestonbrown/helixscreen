// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Automatic tool offset calibration.
//
// klipper-toolchanger ships a CALIBRATE_TOOL_OFFSETS macro
// (examples/calibrate-offsets.cfg) that does the whole job in one blocking
// gcode: heats every nozzle, locates the calibration sensor with the first
// tool, then for every other tool selects it, probes it against the sensor and
// writes the result into that tool's gcode_x/y/z_offset with SET_TOOL_PARAMETER
// + SAVE_TOOL_PARAMETER. Nothing in the macro persists: the staged parameters
// wait for a SAVE_CONFIG, which is exactly what the per-tool offset save path
// (helix::tool_offsets, ToolState's dirty tracking) already handles.
//
// This module is the ONLY place that decides which printers calibrate their
// tool offsets and how. resolve_procedure() walks one table of procedures, in
// precedence order: a printer's own multi-step guided flow (a Snapmaker U1's
// measurement, an INDX's seat-by-hand), the macro above run by the tool offset
// panel, and a changer firmware's macro that only opens a printer-side
// action:prompt, which the entry sends without opening the panel. Callers ask
// that one question and never name the firmware. There is no per-tool entry
// point. A procedure whose macro takes a per-head flag (subset_heads) can leave
// heads out of a run, through subset_gcode(); every other procedure measures
// every head.
//
// VRTX (Slimohan/VRTX) has the same shape under the name VRTX_CALIBRATE: the panel runs
// it, and VRTX keeps the results in save_variables itself.
//
// A PrinterPrompt procedure alone is followed off the console: the printer
// narrates each step as a line, and parse_progress_line() turns it into a
// ProgressEvent. For every other procedure nothing is parsed off the console;
// everything the screen needs is already in subscribed status: which tool is on the carriage
// (`toolchanger`.tool_number, ToolState's active tool), which tools have been measured (the macro's
// SET_TOOL_PARAMETER writes land on the `tool T<n>` objects and reach
// ToolState through helix::tool_offsets), and when the run is over (the rpc
// completes). The panel shows the run's status line and marks the row for the
// tool currently on the carriage; it infers no per-tool progress beyond that,
// because the macro reports none.

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix {
class PrinterDiscovery;
}

namespace helix::tool_offset_calibration {

/// What the Tool Offsets entry does on a printer.
enum class ProcedureKind {
    None,          ///< No automatic calibration: the entry is hidden
    Panel,         ///< The tool offset panel runs a blocking macro (gcode)
    GuidedFlow,    ///< A guided device flow runs (flow_id; ui_guided_device_flow.h)
    PrinterPrompt, ///< gcode opens the printer's own action:prompt, which confirms
                   ///< and runs the measurement; its rpc answers before anything
                   ///< moves, so nothing on this side can follow the run
};

struct Procedure {
    ProcedureKind kind = ProcedureKind::None;
    /// Which row matched, for logs. Empty when none did.
    const char* name = "";
    /// Panel: the blocking macro, its completion the run's. PrinterPrompt: the
    /// prompt-opening macro. Empty otherwise.
    std::string gcode;
    /// GuidedFlow: the flow to start. A printer's own flow may be a setup step
    /// its offsets depend on rather than a measurement (an INDX seats a tool by
    /// hand for its first Z home).
    std::string flow_id;
    /// What the entry does, untranslated (pass it through lv_tr()).
    const char* entry_description = "";
    /// The macro refuses on its own, with a console warning and a successful rpc,
    /// when the printer is not homed or a job holds it. The caller checks first
    /// (start_refusal()) so a refusal never reads as a finished run.
    bool needs_homed_idle = false;
    /// The firmware keeps the offsets itself (its own save file, reapplied at
    /// startup), so a finished run leaves nothing for SAVE_CONFIG.
    bool persists_itself = false;
    /// The macro takes a `T<n>=0|1` flag, defaulting to 1, for each of heads
    /// 0..subset_heads-1, and leaves a head flagged 0 out of the run. Heads from
    /// subset_heads on are always measured. 0 when the macro takes no such flag.
    int subset_heads = 0;
};

/// The gcode that runs @p procedure on only @p heads (0-based head numbers;
/// duplicates and numbers past subset_heads are ignored). The bare gcode when
/// every flagged head is chosen or the procedure takes no subset, and empty when
/// a subset-capable procedure is left with no head to measure.
std::string subset_gcode(const Procedure& procedure, const std::vector<int>& heads);

/// Why this procedure cannot start now, untranslated (pass it through lv_tr()), or
/// nullptr when it can. @p homed is x, y and z; @p job_holds_machine a print running
/// or paused.
const char* start_refusal(const Procedure& procedure, bool homed, bool job_holds_machine);

/// One head's offset after a run, relative to head 0, in microns.
struct HeadOffset {
    int tool = -1;
    int x_um = 0;
    int y_um = 0;
    int z_um = 0;
    /// The head every offset is measured from, zero on every axis by definition
    bool reference = false;
    /// The run said it left this head out: it keeps the position it had and is
    /// offset from the reference as that stands now. False for a head the run
    /// measured, and for one whose line the screen missed.
    bool skipped = false;
};

/// One step of a PrinterPrompt procedure's run that a printer narrates on the
/// console, in firmware-neutral terms. Positions are microns.
struct ProgressEvent {
    enum class Kind {
        Started,  ///< Measuring has begun on this target
        Skipped,  ///< The user left this head out of the run
        Measured, ///< The target's position was measured
        Complete, ///< Every offset is written
        Refused,  ///< The macro declined to run ("Nothing was done"); `text` says why
        Results,  ///< After Complete: every head's stored offset, in `offsets`
        Saved,    ///< A whole run's offsets are saved; needs no step before it
        Ended,    ///< A run in progress cannot still be going (end_progress_run())
    };
    Kind kind = Kind::Started;
    int tool = -1;        ///< The head, or -1 for the station and for Complete
    bool station = false; ///< The target is the calibration station, not a head
    std::optional<int> x_um;
    std::optional<int> y_um;
    std::optional<int> z_um;
    std::string text; ///< Refused: the firmware's own sentence
    /// Results: every head, head 0 first, each relative to head 0 (so head 0
    /// reads zero on every axis)
    std::vector<HeadOffset> offsets;
};

/// Cheap check that a console line may be a progress line. Safe on any thread
/// and meant as the pre-filter before queueing the line to the main thread.
bool is_progress_line(const std::string& line);

/// Classify one console line; nullopt when it narrates no step.
std::optional<ProgressEvent> parse_progress_line(const std::string& line);

/// The longest silence inside a live run. The gap between lines is a head's
/// nozzle heating to purge temperature, the purge, and two measuring passes,
/// which takes minutes (Z-Mod documents "several minutes" for the whole run;
/// a Creator 5 Pro's longest gap is about 4 minutes). An estimate, not a
/// measured bound: a run quiet for longer is treated as aborted.
constexpr std::chrono::minutes kRunSilenceLimit{15};

/// Who hears progress. Set once by the UI; main thread.
using ProgressSink = std::function<void(const ProgressEvent&)>;
void set_progress_sink(ProgressSink sink);

/// Parse @p line and hand the step to the sink. True when the line was a step of
/// a run; a completion sentence with no run in progress, or after the run has
/// been silent too long to still be going, is not one. The stored positions the
/// printer echoes right after the completion sentence are collected, not handed
/// on one by one: the last of them sends a single Results event. Main thread.
bool report_progress_line(const std::string& line, std::chrono::steady_clock::time_point now =
                                                       std::chrono::steady_clock::now());

/// The run cannot still be going (Klippy left ready, the connection dropped).
/// A run that was in progress reaches the sink as Ended, posted to the main
/// thread.
void end_progress_run();

/// The procedure the Tool Offsets entry runs on this printer.
Procedure resolve_procedure(const PrinterDiscovery& hw);

/// Whether the printer offers any tool offset calibration.
bool supported(const PrinterDiscovery& hw);

} // namespace helix::tool_offset_calibration

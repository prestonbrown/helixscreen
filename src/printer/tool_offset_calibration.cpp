// SPDX-License-Identifier: GPL-3.0-or-later

#include "tool_offset_calibration.h"

#include "core/update_queue.h"
#include "indx_contract.h"
#include "printer_discovery.h"
#include "toolchanger_addon.h"
#include "translation_loader.h"

#if HELIX_HAS_SNAPMAKER
#include "snapmaker_nozzle_offset.h"
#endif

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <string_view>

namespace helix::tool_offset_calibration {

namespace {

constexpr const char* kMeasureDescription =
    TR_NOOP("Measure every tool's XYZ offset automatically");

/// klipper-toolchanger's example macro. The command alias is always the
/// uppercased name whatever case printer.cfg spells the section in
/// (klippy/extras/gcode_macro.py), so the constant is the right spelling to
/// send - unlike a SET_GCODE_VARIABLE MACRO= mux key.
constexpr const char* kPanelMacro = "CALIBRATE_TOOL_OFFSETS";

/// VRTX's calibration (Slimohan/VRTX): a blocking macro like the one above that measures
/// every tool on the Nudge probe, writes each result with SET_TOOL_PARAMETER and keeps
/// it in save_variables itself, so the panel only has to run it.
constexpr const char* kVrtxPanelMacro = "VRTX_CALIBRATE";

/// The WonderMaker ZR's calibration with checked samples (GHswitt/wondermaker-zr-ultra-s-fixes):
/// an action:prompt whose Start measures every head against T0, followed by a second prompt
/// with the new offsets and their changes that asks whether to save them. The stock
/// CALIBRATE_OFFSET_ALL_* macros are not offered: they accept samples 0.5 mm apart and save
/// head by head without asking, so one false trigger of the load cell ends up in the offsets.
constexpr const char* kZrPromptMacro = "ZR_CALIBRATE_TOOL_OFFSETS";

/// Z-Mod's Creator 5 calibration (c5pro_display_off.cfg): opens "remove the build
/// plate" in an action:prompt whose OK runs _T_CALIBRATE_EXTRUDERS with the same
/// parameters.
constexpr const char* kPromptMacro = "CALIBRATE_EXTRUDERS";

/// The heads CALIBRATE_EXTRUDERS flags: T0..T3, each `| default(1)`, and
/// _T_CALIBRATE_EXTRUDERS (zmod_color.py) skips a head flagged 0.
constexpr int kPromptMacroFlaggedHeads = 4;

/// OpenCreator's Creator 5 calibration (printer.creator5.cfg): with no
/// arguments it runs C5_OFFSET_WIZARD, an action:prompt that picks the tool,
/// confirms the build plate is out and then measures.
constexpr const char* kWizardPromptMacro = "C5_CALIBRATE_OFFSETS";

/// AFC's `[AFC_Toolchanger <name>]` unit: AFC owns head swaps, each
/// AFC_extruder lane is a tool.
constexpr std::string_view kAfcToolchangerUnitPrefix = "AFC_Toolchanger ";

/// One way a printer calibrates its tool offsets.
struct Row {
    const char* name;
    bool (*detect)(const PrinterDiscovery& hw);
    ProcedureKind kind;
    /// The panel or prompt macro, or the guided flow id.
    const char* target;
    const char* entry_description;
    bool needs_homed_idle = false;
    bool persists_itself = false;
    int subset_heads = 0;
};

bool has_afc_toolchanger_unit(const PrinterDiscovery& hw) {
    const auto& units = hw.afc_unit_object_names();
    return std::any_of(units.begin(), units.end(), [](const std::string& unit) {
        return std::string_view(unit).substr(0, kAfcToolchangerUnitPrefix.size()) ==
               kAfcToolchangerUnitPrefix;
    });
}

/// A tool changer in any dialect: klipper-toolchanger, or a changer firmware
/// toolchanger_addon claims.
bool is_tool_changer(const PrinterDiscovery& hw) {
    return hw.has_tool_changer() || toolchanger_addon::present(hw);
}

bool panel_detect(const PrinterDiscovery& hw) {
    return hw.has_tool_changer() && hw.has_macro(kPanelMacro);
}

bool vrtx_panel_detect(const PrinterDiscovery& hw) {
    return hw.has_tool_changer() && hw.has_macro(kVrtxPanelMacro);
}

bool zr_prompt_detect(const PrinterDiscovery& hw) {
    return toolchanger_addon::wondermaker_zr_present(hw) && hw.has_macro(kZrPromptMacro);
}

bool prompt_detect(const PrinterDiscovery& hw) {
    return is_tool_changer(hw) && hw.has_macro(kPromptMacro);
}

/// OpenCreator's changer is an AFC Toolchanger unit, which no other row counts.
bool wizard_prompt_detect(const PrinterDiscovery& hw) {
    return (is_tool_changer(hw) || has_afc_toolchanger_unit(hw)) &&
           hw.has_macro(kWizardPromptMacro);
}

/// Precedence order: the first row that detects wins.
const Row kRows[] = {
#if HELIX_HAS_SNAPMAKER
    {"Snapmaker nozzle offset", snapmaker::nozzle_offset::supported, ProcedureKind::GuidedFlow,
     snapmaker::nozzle_offset::kGuidedFlowId, kMeasureDescription},
#endif
    {"INDX seat by hand", indx::supports_seat_by_hand, ProcedureKind::GuidedFlow,
     indx::kSeatByHandFlowId, TR_NOOP("Seat a tool by hand for the first Z home")},
    // Before klipper-toolchanger: a [toolchanger] on a ZR is only a view (toolchanger_addon).
    {"WonderMaker ZR", zr_prompt_detect, ProcedureKind::PrinterPrompt, kZrPromptMacro,
     kMeasureDescription},
    {"klipper-toolchanger", panel_detect, ProcedureKind::Panel, kPanelMacro, kMeasureDescription},
    {"VRTX", vrtx_panel_detect, ProcedureKind::Panel, kVrtxPanelMacro, kMeasureDescription,
     /*needs_homed_idle=*/true, /*persists_itself=*/true},
    {"changer firmware offset wizard", wizard_prompt_detect, ProcedureKind::PrinterPrompt,
     kWizardPromptMacro, kMeasureDescription},
    {"changer firmware prompt", prompt_detect, ProcedureKind::PrinterPrompt, kPromptMacro,
     kMeasureDescription, /*needs_homed_idle=*/false, /*persists_itself=*/false,
     kPromptMacroFlaggedHeads},
};

ProgressSink& progress_sink() {
    static ProgressSink sink;
    return sink;
}

/// One line of a changer firmware's calibration narration, classified by the
/// module that owns the dialect.
using ChangerStep = toolchanger_addon::ChangerCalibrationStep;

std::optional<ChangerStep> changer_step(const std::string& line) {
    return toolchanger_addon::parse_changer_calibration_line(line);
}

/// A run is in progress from its first tagged line until its completion line.
/// The completion sentence carries no tag, so a macro that prints the same words
/// outside a run must not read as one.
struct RunState {
    bool active = false;
    std::chrono::steady_clock::time_point last_line;
    /// Heads this run said it left out.
    std::vector<int> skipped;
    /// The run completed and its stored-position summary is still arriving.
    bool collecting_summary = false;
    std::chrono::steady_clock::time_point completed_at;
    /// The summary's lines so far, as the changer firmware's module parsed them.
    std::vector<ChangerStep> stored;
};

RunState& run_state() {
    static RunState state;
    return state;
}

/// How long after the completion sentence the stored-position summary may still
/// arrive. The printer echoes it in the same command, right after the sentence;
/// the bound only stops a later "T<n>: X=" line from reading as part of it.
constexpr std::chrono::seconds kSummaryWindow{30};

/// The Results event for a finished summary, or nullopt when the summary does
/// not hold every head: wrong numbers are worse than none.
std::optional<ProgressEvent> summary_results(const RunState& run) {
    const auto offsets = toolchanger_addon::changer_calibration_offsets(run.stored);
    if (!offsets) {
        return std::nullopt;
    }
    ProgressEvent event;
    event.kind = ProgressEvent::Kind::Results;
    for (const auto& head : *offsets) {
        HeadOffset offset;
        offset.tool = head.tool;
        offset.x_um = head.x_um;
        offset.y_um = head.y_um;
        offset.z_um = head.z_um;
        offset.reference = head.reference;
        offset.skipped =
            std::find(run.skipped.begin(), run.skipped.end(), head.tool) != run.skipped.end();
        event.offsets.push_back(offset);
    }
    return event;
}

/// Stop waiting for a summary that will not complete, saying why.
void abandon_summary(const char* why) {
    RunState& run = run_state();
    if (!run.collecting_summary) {
        return;
    }
    run.collecting_summary = false;
    spdlog::warn("[ToolOffsetCal] Stored-offset summary {} after {} of its lines; no results shown",
                 why, run.stored.size());
}

/// Take one line of the stored-position summary. True when it belongs to one.
/// The printer echoes the heads in order, T0 first, so a line out of that order
/// or one whose numbers do not read ends the summary with nothing shown.
bool collect_summary_line(const ChangerStep& step) {
    RunState& run = run_state();
    if (!run.collecting_summary) {
        return false;
    }
    if (!step.x_um || !step.y_um || !step.z_um) {
        abandon_summary("had an unreadable line");
        return true;
    }
    if (step.tool != static_cast<int>(run.stored.size())) {
        abandon_summary("went out of order");
        return false;
    }
    run.stored.push_back(step);
    if (!step.closes_summary) {
        return true;
    }
    run.collecting_summary = false;
    if (auto results = summary_results(run)) {
        if (progress_sink()) {
            progress_sink()(*results);
        }
    } else {
        spdlog::warn(
            "[ToolOffsetCal] Stored-offset summary incomplete ({} lines); no results shown",
            run.stored.size());
    }
    return true;
}

} // namespace

namespace {

/// VRTX ends every refusal of VRTX_CALIBRATE with this sentence, in a warning echo
/// ("VRTX WARNING: <why> Nothing was done.") that its rpc still answers as a success.
constexpr const char* kVrtxWarningPrefix = "VRTX WARNING: ";
constexpr std::string_view kVrtxRefusalEnd = "Nothing was done.";

std::optional<std::string> vrtx_refusal_text(const std::string& line) {
    const size_t at = line.find(kVrtxWarningPrefix);
    if (at == std::string::npos) {
        return std::nullopt;
    }
    std::string text = line.substr(at + std::string_view(kVrtxWarningPrefix).size());
    while (!text.empty() && (text.back() == ' ' || text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
    if (text.size() < kVrtxRefusalEnd.size() ||
        std::string_view(text).substr(text.size() - kVrtxRefusalEnd.size()) != kVrtxRefusalEnd) {
        return std::nullopt;
    }
    return text;
}

} // namespace

bool is_progress_line(const std::string& line) {
    return line.find("[CALIB] ") != std::string::npos ||
           line.find(kVrtxWarningPrefix) != std::string::npos || changer_step(line).has_value();
}

std::optional<ProgressEvent> parse_progress_line(const std::string& line) {
    using Step = ChangerStep;
    if (auto refusal = vrtx_refusal_text(line)) {
        ProgressEvent event;
        event.kind = ProgressEvent::Kind::Refused;
        event.text = std::move(*refusal);
        return event;
    }
    const auto step = changer_step(line);
    if (!step || step->kind == Step::Kind::Stored) {
        return std::nullopt;
    }
    ProgressEvent event;
    switch (step->kind) {
    case Step::Kind::Started:
        event.kind = ProgressEvent::Kind::Started;
        break;
    case Step::Kind::Skipped:
        event.kind = ProgressEvent::Kind::Skipped;
        break;
    case Step::Kind::Measured:
        event.kind = ProgressEvent::Kind::Measured;
        break;
    case Step::Kind::Complete:
        event.kind = ProgressEvent::Kind::Complete;
        break;
    case Step::Kind::Saved:
        event.kind = ProgressEvent::Kind::Saved;
        break;
    case Step::Kind::Stored:
        return std::nullopt;
    }
    event.tool = step->tool;
    event.station = step->station;
    event.x_um = step->x_um;
    event.y_um = step->y_um;
    event.z_um = step->z_um;
    return event;
}

void set_progress_sink(ProgressSink sink) {
    progress_sink() = std::move(sink);
}

bool report_progress_line(const std::string& line, std::chrono::steady_clock::time_point now) {
    RunState& run = run_state();
    if (run.collecting_summary && now - run.completed_at > kSummaryWindow) {
        abandon_summary("expired");
    }
    if (const auto step = changer_step(line); step && step->kind == ChangerStep::Kind::Stored) {
        return collect_summary_line(*step);
    }
    // The summary follows the completion sentence with nothing between and
    // nothing inside it, so any other line ends it.
    abandon_summary("was cut into by another line");
    const auto event = parse_progress_line(line);
    if (!event) {
        return false;
    }
    // A refusal answers a start and a save confirmation stands alone: neither
    // joins a run in progress.
    if (event->kind == ProgressEvent::Kind::Refused || event->kind == ProgressEvent::Kind::Saved) {
        if (progress_sink()) {
            progress_sink()(*event);
        }
        return true;
    }
    if (run.active && now - run.last_line > kRunSilenceLimit) {
        run.active = false;
    }
    if (event->kind == ProgressEvent::Kind::Complete) {
        if (!run.active) {
            return false;
        }
        run.active = false;
        run.collecting_summary = true;
        run.completed_at = now;
        run.stored.clear();
    } else {
        if (!run.active) {
            run.skipped.clear();
        }
        run.active = true;
        run.last_line = now;
        if (event->kind == ProgressEvent::Kind::Skipped && event->tool >= 0) {
            run.skipped.push_back(event->tool);
        }
    }
    if (progress_sink()) {
        progress_sink()(*event);
    }
    return true;
}

void end_progress_run() {
    RunState& run = run_state();
    const bool was_active = run.active;
    run.active = false;
    abandon_summary("ended with the run");
    if (!was_active) {
        return;
    }
    // A backend stopping may end the run off the main thread; the sink hears it
    // on the main thread, as it hears every other event.
    helix::ui::queue_update("ToolOffsetCal::progress_run_ended", [] {
        if (progress_sink()) {
            ProgressEvent event;
            event.kind = ProgressEvent::Kind::Ended;
            progress_sink()(event);
        }
    });
}

Procedure resolve_procedure(const PrinterDiscovery& hw) {
    for (const auto& row : kRows) {
        if (!row.detect(hw)) {
            continue;
        }
        Procedure p;
        p.kind = row.kind;
        p.name = row.name;
        p.entry_description = row.entry_description;
        p.needs_homed_idle = row.needs_homed_idle;
        p.persists_itself = row.persists_itself;
        p.subset_heads = row.subset_heads;
        if (row.kind == ProcedureKind::GuidedFlow) {
            p.flow_id = row.target;
        } else {
            p.gcode = row.target;
        }
        return p;
    }
    return {};
}

const char* start_refusal(const Procedure& procedure, bool homed, bool job_holds_machine) {
    if (!procedure.needs_homed_idle) {
        return nullptr;
    }
    if (job_holds_machine) {
        return TR_NOOP("Tool offsets cannot be calibrated during a print");
    }
    if (!homed) {
        return TR_NOOP("Home the printer first: the calibration needs X, Y and Z homed");
    }
    return nullptr;
}

std::string subset_gcode(const Procedure& procedure, const std::vector<int>& heads) {
    if (procedure.subset_heads <= 0) {
        return procedure.gcode;
    }
    std::vector<bool> chosen(static_cast<size_t>(procedure.subset_heads), false);
    for (const int head : heads) {
        if (head >= 0 && head < procedure.subset_heads) {
            chosen[static_cast<size_t>(head)] = true;
        }
    }
    const auto count = std::count(chosen.begin(), chosen.end(), true);
    if (count == 0) {
        return {};
    }
    if (count == procedure.subset_heads) {
        return procedure.gcode;
    }
    std::string gcode = procedure.gcode;
    for (int head = 0; head < procedure.subset_heads; ++head) {
        gcode += " T" + std::to_string(head) + (chosen[static_cast<size_t>(head)] ? "=1" : "=0");
    }
    return gcode;
}

bool supported(const PrinterDiscovery& hw) {
    return resolve_procedure(hw).kind != ProcedureKind::None;
}

} // namespace helix::tool_offset_calibration

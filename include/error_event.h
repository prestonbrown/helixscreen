// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cctype>
#include <optional>
#include <string>
#include <vector>

namespace helix {

class PrinterDiscovery;

enum class ErrorSeverity { INFO, WARNING, CRITICAL };

enum class ErrorSource {
    GENERIC,
    KLIPPER,
    HEATER,
    AFC,
    CFS,
    IFS,
    QIDI,
    HAPPY_HARE,
    SNAPMAKER,
    ACE,
    TOOLCHANGER,
    OPENAMS
};

/// Whether @p source is a filament system's own (a multi-material unit or box):
/// every source but the printer's firmware, a heater, a tool changer and an
/// unknown origin.
[[nodiscard]] constexpr bool is_filament_system_source(ErrorSource source) {
    return source != ErrorSource::GENERIC && source != ErrorSource::KLIPPER &&
           source != ErrorSource::HEATER && source != ErrorSource::TOOLCHANGER;
}

/// A one-tap fix offered alongside an error, rendered as a button by
/// RecoveryModalPresenter. Two kinds of producer populate these: the generic
/// error_classify::classify() for the codes whose error-table row offers a fix
/// (printer::klipper_error_classify) plus the paused-print Resume/OK fallbacks, and
/// the AMS backends' own build_recovery_actions(), which derive a context-aware
/// set from live hardware state (AFC, Happy Hare, AD5X IFS; QIDI hardcodes a
/// lone dismiss). An empty list is meaningful, not merely unpopulated — it is
/// what makes decide_presentation() choose MODAL over MODAL_WITH_RECOVER.
struct RecoveryAction {
    std::string label;   ///< Button label, e.g. "Unload"
    std::string gcode;   ///< G-code to run on tap
    std::string log_tag; ///< spdlog tag on tap
    std::string style;   ///< "" (neutral) | "primary" | "danger" — maps to PromptButton.color
    /// True when running @ref gcode pushes filament through the nozzle, so it
    /// needs the hotend at or above Klipper's min_extrude_temp. The presenter
    /// preheats and defers the send instead of firing into a cold nozzle: the
    /// heater can be off by the time the user taps (the post-op cooldown timer
    /// armed by an earlier operation, TURN_OFF_HEATERS on a print ERROR, or
    /// Klipper's idle_timeout), and a cold recovery fails exactly like the
    /// operation that raised the error. False for anything that moves filament
    /// only between the lane and the spool, or that just clears state.
    bool needs_hot_nozzle = false;
    /// Asked before the gcode is sent, as the body of a confirm titled with
    /// label; empty sends on the tap.
    std::string confirm_message;
    /// The gcode runs a firmware macro that homes the toolhead itself when it is
    /// not homed, which mid-print drives the nozzle into the part. Offered only
    /// on a homed toolhead, and refused on the tap unless homed_axes still reads
    /// "xyz": an M84 or a Klipper error can clear it while the dialog is up.
    bool requires_homed = false;
    /// The gcode resumes or re-runs a step of a paused print, and anywhere else
    /// it moves filament and heats on state the print no longer holds.
    /// Offered only into a paused print, and refused on the tap unless the
    /// print still reads paused: it can be resumed or cancelled from another
    /// client while the dialog is up.
    bool requires_paused = false;
    /// Id of a guided device flow (ui_guided_device_flow.h) the tap opens in place
    /// of sending @ref gcode, which stays empty. The flow owns its own safety
    /// checks, so a flow that heats refuses its start while a print holds the
    /// machine exactly as it does from any other entry.
    std::string guided_flow;
    /// The lane a lane flow (kLoadLaneFlowId, kUnloadLaneFlowId) acts on; -1 otherwise.
    int lane = -1;
    /// The lane @ref gcode moves filament on when the firmware, not the
    /// command, decides which (a retry of a step it recorded); -1 otherwise.
    /// Fault text about any other lane must not stand above this action, so
    /// AmsState::standing_fault() drops it when it swaps in a cause that does
    /// not name this lane.
    int acts_on_lane = -1;
    /// The action loads a lane through a hub that another lane's filament blocks
    /// (ErrorEvent::hub_blocked): the fault dialog holds it until the hub reads clear.
    bool waits_for_clear_hub = false;
    /// The lane this action loads during a paused print, or -1. Once the filament
    /// system reports that lane loaded, the presenter offers Resume; the action
    /// itself resumes nothing, since a firmware load that fails still pauses.
    int resume_after_load_lane = -1;
};

/// The one rule for an action bound to a lane (RecoveryAction::acts_on_lane):
/// it stands only under text that names that lane. Drops every such action
/// whose lane is not @p named_lane, the lane the shown text names (-1 when it
/// names none).
inline void keep_lane_actions_named(std::vector<RecoveryAction>& actions, int named_lane) {
    std::vector<RecoveryAction> kept;
    for (auto& a : actions) {
        if (a.acts_on_lane < 0 || a.acts_on_lane == named_lane) {
            kept.push_back(std::move(a));
        }
    }
    actions = std::move(kept);
}

/// Guided flows any producer may name in RecoveryAction::guided_flow: the way on
/// from a fault that is not one gcode. ui_guided_device_flow.cpp registers them.
/// Opens the Filament panel, where each head's own Load and Unload live.
inline constexpr const char* kOpenFilamentFlowId = "open_filament";
/// Asks to cancel the print, through the same confirmation the Stop button raises.
inline constexpr const char* kCancelPrintFlowId = "cancel_print";
/// Loads RecoveryAction::lane again in place, through the filament system's own
/// load: the same refusals and progress as the Filament panel's Load.
inline constexpr const char* kLoadLaneFlowId = "load_lane";
/// Unloads RecoveryAction::lane in place, as the Filament panel's Unload does.
inline constexpr const char* kUnloadLaneFlowId = "unload_lane";
/// Opens the filament system's clog detection settings (its "accessories"
/// Device Operations section).
inline constexpr const char* kClogSettingsFlowId = "clog_settings";

/// A load the hub refused because another lane's filament is still in it.
struct HubBlockedLoad {
    /// The lane that could not load (0-based slot index).
    int loading_lane = -1;
    /// The lane whose filament is in the hub, or -1 when the status cannot say.
    int hub_lane = -1;
    /// hub_lane as the fault text names it; empty when hub_lane is -1.
    std::string hub_lane_name;
    /// The body once the hub reads clear ("The hub is clear. lane1 can load now.").
    std::string clear_text;
};

/// Result of classifying one gcode-response line. Produced by the pure
/// `error_classify::classify()`; consumed by the router's presenter.
struct ErrorEvent {
    ErrorSource source = ErrorSource::GENERIC;
    ErrorSeverity severity = ErrorSeverity::WARNING;
    std::string title;  ///< short, already-translated; "" -> presenter default
    std::string detail; ///< FULL, untruncated, translated message text
    /// FULL, untruncated, UN-translated text exactly as Klipper sent it (the
    /// `!!`/`Error:` prefix stripped, nothing else). This is the cross-channel
    /// dedup identity: the RPC channel records Klipper's raw wording, while
    /// `detail` may be the wording table's cause and fix for it
    /// (error_wording). Comparing raw-to-raw keeps both sides
    /// in the same normalization. Empty when a classifier doesn't populate it,
    /// in which case `detail` is already the raw text.
    std::string raw_detail;
    std::string code; ///< Klipper error code if any ("key840"), else ""
    std::vector<RecoveryAction> recovery_actions;
    bool sticky = false;
    /// The line is a notice the firmware sent through its error channel: it
    /// reports something done for the user and stops nothing. Set only by a
    /// classifier that knows the wording. Draws as a warning toast, not a fault.
    bool notice = false;
    /// The firmware refused a command the user just sent, and this event says
    /// why. The router presents it even when the command's RPC caller recorded
    /// the same rejection, and that caller hands its own report to the router
    /// (rpc_error_correlation::report_unless_explained). Each refusal answers a fresh
    /// command, so it shows again even if the user dismissed an identical one.
    bool command_refusal = false;
    /// The filament lane (a filament sensor's lane index) whose runout this
    /// fault reports, or -1 when it reports none. A backend that reports the
    /// fault by head fills it only where its heads and its sensor lanes share
    /// one index. A runout dialog already on
    /// screen for that lane explains it, so its toast stands down.
    int runout_lane = -1;
    /// The fault outlived the job it stopped and means nothing now. The
    /// classifier that owns the fault claims the line, so no later classifier
    /// reports it in the firmware's raw words, and nothing presents it.
    bool leftover = false;
    /// The title prefix of the firmware's own action:prompt dialog that
    /// reports this same fault, or empty when it raises none. The fault dialog
    /// stands in for that prompt whichever arrives first.
    std::string firmware_prompt;
    /// Set when this fault is a load the hub refused because filament already sits
    /// in it. The fault dialog then offers a jog for the lane in the hub and holds
    /// the load until the hub reads clear.
    std::optional<HubBlockedLoad> hub_blocked;
};

/// Inputs the classifier needs beyond the raw line. Kept as a plain struct
/// so the classifier stays pure and unit-testable without globals.
struct ClassifyContext {
    bool is_paused = false;   ///< print currently paused (pause_resume.is_paused)
    bool is_printing = false; ///< print active (print_stats.state == "printing")
    /// The printer's discovery, for wording rows a firmware adds; nullptr
    /// asks only the rows every printer shares.
    const PrinterDiscovery* hw = nullptr;
    /// print_stats.state == "paused". Klipper reports it before pause_resume's
    /// is_paused while a PAUSE is still running, so a fault raised in that gap
    /// still belongs to a job.
    bool is_job_paused = false;
    /// This host just interrupted a running command (a cancel's
    /// HEATER_INTERRUPT), so the firmware's "Command interrupted" answers it
    /// and reports no fault.
    bool interrupt_requested = false;
};

/// Which error shape a gcode-response line carries. The two mark different
/// failures — `!!` is a broadcast, `Error:` a command response — and
/// classification keys off which one.
enum class GcodeErrorPrefix { None, Bang, Error };

struct GcodeErrorLine {
    GcodeErrorPrefix prefix = GcodeErrorPrefix::None;
    /// The line with its error prefix and one following space stripped.
    std::string text;
};

/// Split one gcode-response line into its error prefix (if any) and the text
/// after it. `None` for every non-error line — `//` comments, `ok` acks,
/// status — the single rule every classifier applies before reading a line,
/// so a comment quoting an error's wording can never classify.
[[nodiscard]] inline GcodeErrorLine parse_gcode_error_line(const std::string& line) {
    if (line.size() >= 2 && line[0] == '!' && line[1] == '!') {
        return {GcodeErrorPrefix::Bang,
                (line.size() >= 3 && line[2] == ' ') ? line.substr(3) : line.substr(2)};
    }
    if (line.size() >= 6) {
        std::string p = line.substr(0, 5);
        for (auto& c : p)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (p == "error" && line[5] == ':') {
            return {GcodeErrorPrefix::Error,
                    (line.size() >= 7 && line[6] == ' ') ? line.substr(7) : line.substr(6)};
        }
    }
    return {};
}

/// True for a line Klipper marks as an error: `!! ` from any command that raises, or
/// an `Error:` prefix. An info line (`// ...`) never is, whatever words it carries: a
/// raising command always follows its details with a `!!` line, and a firmware reports
/// a sensor retry or a fit residual as info while the command runs on.
[[nodiscard]] inline bool is_klipper_error_line(const std::string& line) {
    return parse_gcode_error_line(line).prefix != GcodeErrorPrefix::None;
}

} // namespace helix

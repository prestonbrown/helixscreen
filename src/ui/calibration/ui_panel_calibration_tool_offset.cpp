// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_calibration_tool_offset.h"

#include "ui_calibration_holds.h"
#include "ui_callback_helpers.h"
#include "ui_emergency_stop.h"
#include "ui_error_reporting.h"
#include "ui_guided_device_flow.h"
#include "ui_head_picker_overlay.h"
#include "ui_modal.h"
#include "ui_nav.h"

#include "ams_state.h"
#include "app_globals.h"
#include "bed_plate_context.h"
#include "calibration_abort.h"
#include "calibration_history_store.h"
#include "core/observer_factory.h"
#include "core/run_after.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "filament_op_execute.h"
#include "format_utils.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "macro_executor.h"
#include "macro_param_cache.h"
#include "print_lifecycle_state.h"
#include "printer_calibration_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "tool_offsets.h"
#include "tool_state.h"
#include "toolhead_homing.h"
#include "z_offset_utils.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <memory>

namespace helix::ui {

namespace cal = helix::tool_offset_calibration;

namespace {

/// The panel whose run is in flight, so a console line reaches the run it belongs to.
ToolOffsetCalibrationPanel*& running_panel() {
    static ToolOffsetCalibrationPanel* panel = nullptr;
    return panel;
}

/// The blocking macro the panel runs, or empty when this printer's entry runs
/// some other procedure.
std::string panel_macro() {
    const cal::Procedure p = cal::resolve_procedure(get_printer_state().get_discovery());
    return p.kind == cal::ProcedureKind::Panel ? p.gcode : std::string{};
}

/// The calibration hub counts the tool offsets as done, however they were run.
void record_tool_offsets_run(helix::IMoonrakerAPI* api) {
    if (api) {
        helix::calibration::CalibrationHistory::instance().record(*api, "tool_offsets", "",
                                                                  nlohmann::json::object());
    }
}

} // namespace

// LIFECYCLE

ToolOffsetCalibrationPanel::~ToolOffsetCalibrationPanel() {
    if (running_panel() == this) {
        running_panel() = nullptr;
    }
    idle_wait_observer_.reset();
    tools_observer_.reset();
    subjects_.deinit_all();
    subjects_initialized_ = false;
}

void ToolOffsetCalibrationPanel::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_STRING(status_, status_buffer_, "", "tool_cal_status", subjects_);
    UI_MANAGED_SUBJECT_STRING(hint_, hint_buffer_, "", "tool_cal_hint", subjects_);
    UI_MANAGED_SUBJECT_INT(active_, 0, "tool_cal_active", subjects_);
    // The per-row subjects live in pools sized by refresh_rows(); only the
    // row count is a fixed subject.
    UI_MANAGED_SUBJECT_INT(tool_count_, 0, "tool_cal_tool_count", subjects_);

    subjects_initialized_ = true;
}

void ToolOffsetCalibrationPanel::register_callbacks() {
    register_xml_callbacks({
        {"on_tool_cal_start",
         [](lv_event_t*) { get_global_tool_offset_cal_panel().start_calibration(); }},
        {"on_tool_cal_stop",
         [](lv_event_t*) { get_global_tool_offset_cal_panel().abort_in_progress_calibration(); }},
        {"on_tool_cal_save",
         [](lv_event_t*) { get_global_tool_offset_cal_panel().save_offsets(); }},
    });
}

lv_obj_t* ToolOffsetCalibrationPanel::create(lv_obj_t* parent) {
    // Start the <repeat> at zero rows: on_ui_destroyed() reclaimed the pools,
    // so a stale count would build rows bound to unregistered subjects.
    // refresh_rows() below sizes the pools and sets the real count.
    lv_subject_set_int(&tool_count_, 0);
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }
    // Build the rows now: a hot-reload rebuild while hidden does not re-run
    // on_activate(), and this is what the macros panel does in its create().
    ui_alive_ = true;
    refresh_rows();
    // The measuring highlight follows the mounted head for as long as the rows
    // exist, shown or not, as a binding to the mounted tool would.
    auto& tools = helix::ToolState::instance();
    active_tool_observer_ = helix::ui::observe<int>(
        tools.get_active_tool_subject(), this,
        [](ToolOffsetCalibrationPanel* self, int /*tool*/) { self->refresh_mounted(); },
        tools.get_subjects_lifetime());
    return overlay_root_;
}

void ToolOffsetCalibrationPanel::on_ui_destroyed() {
    // The rows are gone; reclaim their name-registered subjects while LVGL is
    // still live, as the macros panel does for its list.
    ui_alive_ = false;
    active_tool_observer_.reset();
    row_x_.reclaim();
    row_y_.reclaim();
    row_z_.reclaim();
    row_label_.reclaim();
    row_mounted_.reclaim();
    lv_subject_set_int(&tool_count_, 0);
}

void ToolOffsetCalibrationPanel::on_activate() {
    OverlayBase::on_activate();

    auto& tools = helix::ToolState::instance();
    // The values on the rows ARE ToolState's offsets; follow them so a run's
    // SET_TOOL_PARAMETER writes (and anything else that moves an offset) show
    // up without a refresh of our own. The lifetime token matters: without it
    // the guard never learns the subject died (#705).
    tools_observer_ = helix::ui::observe<int>(
        tools.get_tools_version_subject(), this,
        [](ToolOffsetCalibrationPanel* self, int /*version*/) { self->on_tools_changed(); },
        tools.get_subjects_lifetime());

    // The subject follows the run, never the other way round: a run that
    // ended while the panel was away has already cleared it, and one that
    // could not start never set it.
    lv_subject_set_int(&active_, run_active_ ? 1 : 0);
    if (!run_active_) {
        lv_subject_set_string(&status_, last_error_.empty() ? lv_tr("Ready to calibrate")
                                                            : last_error_.c_str());
    }
    // The macro's own description: is the instruction text, read from the
    // cache discovery filled from configfile.config - as the macros panel
    // reads every description. Without one, say only what is true of every
    // implementation: how it heats, probes and which tool it measures
    // against is the macro's business, not this screen's.
    const std::string desc = helix::MacroParamCache::instance().get(panel_macro()).description;
    lv_subject_set_string(&hint_, desc.empty() ? lv_tr("Runs the printer's tool offset calibration "
                                                       "for every tool.")
                                               : desc.c_str());
    refresh_rows();
}

void ToolOffsetCalibrationPanel::on_deactivating(DeactivateReason reason) {
    // A run keeps going on the printer whether or not the panel is on screen.
    // The observers stay with it: ToolState keeps publishing, and the rows
    // must be right when the panel comes back. So does the run's completion:
    // the base expires lifetime_ right after this hook returns, which is why
    // the run and save callbacks ride on object_lifetime_ instead.
    spdlog::debug("[ToolOffsetCal] on_deactivating({})", deactivate_reason_name(reason));
}

void ToolOffsetCalibrationPanel::cleanup() {
    object_lifetime_.invalidate();
    holds_.release();
    finish_idle_wait();
    tools_observer_.reset();
    active_tool_observer_.reset();
    if (overlay_root_) {
        helix::nav::unregister_overlay(overlay_root_);
    }
    OverlayBase::cleanup();
}

// ROWS

void ToolOffsetCalibrationPanel::refresh_rows() {
    if (!subjects_initialized_) {
        return;
    }
    if (!ui_alive_) {
        // The panel object outlives its widgets, so an observer or a
        // reactivation can land here with the pools reclaimed. Re-growing them
        // for a <repeat> that no longer exists would register subjects nothing
        // reads and leave a stale count for the next build.
        spdlog::debug("[ToolOffsetCal] refresh_rows() skipped - overlay UI not alive");
        return;
    }
    // One row per head: where tools are lanes, several lanes share a head and
    // its offsets.
    const size_t count = helix::ToolState::instance().physical_heads().size();
    // Pools first, count last: the <repeat> rebuilds on the count and binds
    // each new row to tool_cal_*_<i> by name, so every slot must exist and
    // hold its value before the rows are built.
    row_x_.ensure_size(count);
    row_y_.ensure_size(count);
    row_z_.ensure_size(count);
    row_label_.ensure_size(count);
    row_mounted_.ensure_size(count);
    for (size_t i = 0; i < count; ++i) {
        refresh_row_values(static_cast<int>(i));
    }
    lv_subject_set_int(&tool_count_, static_cast<int>(count));
}

void ToolOffsetCalibrationPanel::refresh_mounted() {
    if (!subjects_initialized_ || !ui_alive_) {
        return;
    }
    auto& tools = helix::ToolState::instance();
    const auto& heads = tools.physical_heads();
    const int mounted = lv_subject_get_int(tools.get_active_tool_subject());
    const size_t rows = std::min(heads.size(), row_mounted_.size());
    for (size_t i = 0; i < rows; ++i) {
        row_mounted_.set_int(i, heads[i].holds_tool(mounted) ? 1 : 0);
    }
}

void ToolOffsetCalibrationPanel::refresh_row_values(int head_index) {
    auto& tools = helix::ToolState::instance();
    const auto& heads = tools.physical_heads();
    if (head_index < 0 || head_index >= static_cast<int>(heads.size())) {
        return;
    }
    const helix::PhysicalHead& head = heads[static_cast<size_t>(head_index)];
    const auto slot = static_cast<size_t>(head_index);
    row_label_.set_string(slot, helix::ui::active_head_label(tools.head_identity(head),
                                                             helix::ui::ToolLabelForm::Short));
    row_mounted_.set_int(
        slot, head.holds_tool(lv_subject_get_int(tools.get_active_tool_subject())) ? 1 : 0);
    const int tool = tools.offset_tool_for(head.tool_indices.front());
    helix::xml::IndexedSubjectPool* pools[] = {&row_x_, &row_y_, &row_z_};
    for (helix::Axis axis : helix::kAllAxes) {
        const int idx = helix::axis_index(axis);
        if (!tools.tool_offset_known(tool, axis)) {
            pools[idx]->set_string(slot, "--");
            continue;
        }
        // Plain number, no unit: the column header says mm, and the sign is
        // the whole point of an offset.
        pools[idx]->set_string(slot, fmt::format("{:+.3f}", tools.tool_offset_mm(tool, axis)));
    }
}

// RUN

bool ToolOffsetCalibrationPanel::printer_supports_calibration() {
    return cal::supported(get_printer_state().get_discovery());
}

std::string ToolOffsetCalibrationPanel::start_prompt() const {
    // The macro's own description when the config provides one - it knows
    // its temperatures, its sensor and its reference - else the built-in
    // note. Either way the one condition no firmware can check leads: a blob
    // of filament on a nozzle gets measured as part of the nozzle.
    std::string text = lv_tr("Make sure every nozzle is clean. Clear the bed first.");
    text += "\n\n";
    text += hint_buffer_;
    text += "\n\n";
    text += lv_tr("Every tool's offsets are measured again and replace the current ones. "
                  "Save afterwards to keep the result.");
    return text;
}

void ToolOffsetCalibrationPanel::start_calibration() {
    if (run_active_) {
        return;
    }
    if (!printer_supports_calibration()) {
        NOTIFY_ERROR("{}", lv_tr("This printer cannot calibrate tool offsets automatically"));
        return;
    }
    // A macro that refuses with only a console warning would read as a finished run.
    auto& ps = get_printer_state();
    if (const char* reason = cal::start_refusal(
            cal::resolve_procedure(ps.get_discovery()), helix::toolhead_is_homed(ps),
            job_holds_machine(ps.print_state().get_print_lifecycle()))) {
        NOTIFY_WARNING("{}", lv_tr(reason));
        lv_subject_set_string(&status_, lv_tr(reason));
        return;
    }
    confirm_calibration();
}

void ToolOffsetCalibrationPanel::confirm_calibration() {
    if (run_active_) {
        return;
    }
    // The one question before the machine moves; Calibrate also marks the bed cleared.
    helix::confirm_calibration_start(lv_tr("Calibrate tool offsets?"), start_prompt(),
                                     lv_tr("Calibrate"), lifetime_.token(),
                                     []() { get_global_tool_offset_cal_panel().begin_run(); });
}

void ToolOffsetCalibrationPanel::begin_run() {
    if (run_active_) {
        return;
    }
    auto* api = get_moonraker_api();
    if (!api) {
        spdlog::warn("[ToolOffsetCal] No API - cannot start calibration");
        return;
    }
    const std::string gcode = panel_macro();
    if (gcode.empty()) {
        NOTIFY_ERROR("{}", lv_tr("This printer cannot calibrate tool offsets automatically"));
        return;
    }

    const size_t tool_count = helix::ToolState::instance().tools().size();
    if (tool_count == 0) {
        // ToolState is empty between an AMS topology clear and the next
        // init_tools(): nothing to calibrate, and nothing to show a result on.
        NOTIFY_ERROR("{}", lv_tr("No tools to calibrate"));
        return;
    }
    helix::ToolState::instance().snapshot_offsets_for_run();
    set_run_active(true);
    last_error_.clear();
    run_refusal_.clear();
    lv_subject_set_string(&status_, lv_tr("Calibrating..."));

    spdlog::info("[ToolOffsetCal] Running {} over {} tools", gcode, tool_count);
    // Moonraker's printer.gcode.script answers when the script finishes, so
    // the success callback IS the completion signal. A full run heats and
    // probes every tool, which can pass the default macro ceiling.
    api->execute_gcode(
        gcode,
        object_lifetime_.bg_cb("ToolOffsetCal::done", [this]() { on_run_finished(true, ""); }),
        object_lifetime_.bg_cb("ToolOffsetCal::error",
                               [this](const MoonrakerError& err) { on_run_rpc_error(err); }),
        kCalibrationTimeoutMs);
}

void ToolOffsetCalibrationPanel::on_run_rpc_error(const MoonrakerError& err) {
    if (!run_active_) {
        return; // a Stop already settled it
    }
    // The rpc ceiling is not the printer's: Moonraker never times out
    // printer.gcode.script, so an expiry while Klipper still reports
    // idle_timeout "Printing" means the macro is still running - and failing
    // the run here would re-enable Save under a queue the macro still blocks.
    // Complete on the busy->idle edge instead, as PrintPreparationManager does
    // for a pre-start macro that outlives its ceiling.
    if (err.type == MoonrakerErrorType::TIMEOUT &&
        lv_subject_get_int(
            get_printer_state().calibration_state().get_idle_timeout_printing_subject()) == 1) {
        begin_idle_wait();
        return;
    }
    on_run_finished(false, err.localized_message());
}

void ToolOffsetCalibrationPanel::begin_idle_wait() {
    if (idle_wait_active_) {
        return;
    }
    spdlog::warn("[ToolOffsetCal] Calibration rpc timed out with the printer still busy - "
                 "waiting for the busy->idle edge");
    idle_wait_active_ = true;
    lv_subject_set_string(&status_, lv_tr("Calibration may still be running — response timed out"));

    // Backstop: the macro already had a full ceiling on the rpc side; a
    // printer still busy after another one is wedged. Re-read the subject when
    // it fires - an edge that landed between the last notification and the
    // timer is a finished run.
    idle_wait_backstop_.begin(kCalibrationTimeoutMs, [this]() {
        const bool still_busy =
            lv_subject_get_int(
                get_printer_state().calibration_state().get_idle_timeout_printing_subject()) == 1;
        finish_idle_wait();
        if (still_busy) {
            spdlog::error(
                "[ToolOffsetCal] Printer still busy after the backstop - failing the run");
            on_run_finished(false, "");
            return;
        }
        on_run_finished(true, "");
    });
    // The edge is the normal completion. observe<int> defers the handler
    // through the UpdateQueue, so the observer can be torn down from inside it.
    helix::PrinterState& ps = get_printer_state();
    idle_wait_observer_ = helix::ui::observe<int>(
        ps.calibration_state().get_idle_timeout_printing_subject(), this,
        [](ToolOffsetCalibrationPanel* self, int busy) {
            if (!self->idle_wait_active_ || busy == 1) {
                return;
            }
            // observe<int> defers through the UpdateQueue, so `busy` is the
            // value at notification time. A printer busy again by the time this
            // runs is still working through the macro, and completing the run
            // here would re-enable Save under a queue it still blocks. Read the
            // subject now, as the backstop does when it fires.
            if (lv_subject_get_int(
                    get_printer_state().calibration_state().get_idle_timeout_printing_subject()) ==
                1) {
                return;
            }
            self->finish_idle_wait();
            spdlog::info("[ToolOffsetCal] Printer went idle after the rpc timeout - "
                         "treating the run as finished");
            self->on_run_finished(true, "");
        },
        ps.get_subjects_lifetime());
}

void ToolOffsetCalibrationPanel::finish_idle_wait() {
    idle_wait_active_ = false;
    // Observer first, so a queued stale notification finds the guard dead.
    idle_wait_observer_.reset();
    idle_wait_backstop_.end();
}

void ToolOffsetCalibrationPanel::set_run_active(bool active) {
    run_active_ = active;
    if (active) {
        running_panel() = this;
    } else if (running_panel() == this) {
        running_panel() = nullptr;
    }
    lv_subject_set_int(&active_, active ? 1 : 0);
    // A run heats and probes every tool: the E-stop shows until it ends.
    holds_.apply(helix::calibration::StageNeeds{/*machine_busy=*/active, /*hands_on=*/false});
}

void ToolOffsetCalibrationPanel::on_run_refused(const std::string& text) {
    if (run_active_) {
        run_refusal_ = text;
    }
}

void ToolOffsetCalibrationPanel::on_run_finished(bool ok, const std::string& error) {
    if (!run_active_) {
        return; // a Stop already settled it
    }
    finish_idle_wait();
    set_run_active(false);

    if (ok && !run_refusal_.empty()) {
        // Not `error`: a rpc that succeeded has none, the macro's own sentence is the reason.
        std::string refusal = std::move(run_refusal_);
        run_refusal_.clear();
        on_run_failed(refusal);
        return;
    }
    if (ok) {
        spdlog::info("[ToolOffsetCal] Calibration finished");
        const cal::Procedure procedure =
            cal::resolve_procedure(get_printer_state().get_discovery());
        if (procedure.persists_itself) {
            // The firmware saved every result itself and reapplies it at startup: they are
            // not unsaved edits, and a SAVE_CONFIG would only restart Klipper for nothing.
            // Only after a fresh read: the last tool's offset can still be in flight.
            helix::ToolState::instance().settle_run_offsets(get_moonraker_client(),
                                                            get_printer_state().get_discovery());
            lv_subject_set_string(&status_,
                                  lv_tr("Calibration complete - the printer saved the offsets"));
        } else {
            lv_subject_set_string(&status_,
                                  lv_tr("Calibration complete - save to keep the offsets"));
        }
        return;
    }
    on_run_failed(error);
}

void ToolOffsetCalibrationPanel::on_run_failed(const std::string& error) {
    last_error_ = error.empty() ? lv_tr("Calibration failed") : error;
    spdlog::error("[ToolOffsetCal] Calibration failed: {}", last_error_);
    lv_subject_set_string(&status_, last_error_.c_str());
    // The refusal is a one-time event with a verbatim firmware message; a
    // dismissible alert, not a permanent card. Off screen it is a toast: the
    // status line carries last_error_ when the panel comes back.
    if (is_visible()) {
        helix::ui::modal_alert(lv_tr("Calibration failed"), last_error_.c_str(),
                               ModalSeverity::Error);
    } else {
        NOTIFY_ERROR("{}", last_error_);
    }
}

bool ToolOffsetCalibrationPanel::abort_in_progress_calibration() {
    if (!run_active_) {
        return false;
    }
    spdlog::info("[ToolOffsetCal] Aborting calibration (M112 + firmware restart)");

    // E-stop + firmware restart: klippy comes back, so this is an expected
    // reconnect, not a fault. Same call as the PID and input-shaper aborts.
    auto* api = get_moonraker_api();
    helix::ui::begin_expected_klippy_restart("Firmware restarting...", api);

    // Drop the in-flight execute_gcode callbacks: they would report the M112
    // shutdown as the run's failure.
    object_lifetime_.invalidate();
    finish_idle_wait();
    set_run_active(false);
    lv_subject_set_string(&status_, lv_tr("Stopped"));

    helix::emergency_stop_and_restart(api, "ToolOffsetCal");
    return true;
}

// SAVE

void ToolOffsetCalibrationPanel::save_offsets() {
    if (run_active_) {
        spdlog::warn("[ToolOffsetCal] Ignoring Save while a calibration is running");
        return;
    }
    // The button is disabled for both of these; this is the same refusal for
    // any other way in (as the bypass toggle refuses mid-print in code too).
    // A print can start from the web UI while this overlay is open, and Save
    // ends in SAVE_CONFIG, which restarts Klipper under it.
    if (job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
        NOTIFY_WARNING(lv_tr("Cannot save offsets while printing"));
        spdlog::info("[ToolOffsetCal] Refused Save - a job holds the machine");
        return;
    }
    // One definition of "is there an offset worth saving", shared with the
    // header and Controls saves rather than spelled out again here.
    helix::PrinterState& ps = get_printer_state();
    const helix::zoffset::SaveAvailability facts = helix::zoffset::current_save_availability();
    if (!facts.tools_dirty) {
        return;
    }
    // Warn only when a restart is actually coming, as the header's save
    // decides it: a pending machine-wide babystep always ends in SAVE_CONFIG,
    // and so do staged tool parameters; a firmware that persists immediately
    // restarts nothing.
    const bool restart_expected =
        helix::zoffset::folds_global(facts) ||
        (facts.tools_dirty &&
         helix::tool_offsets::persist_requires_save_config(ps.get_discovery()));
    if (!restart_expected) {
        send_save();
        return;
    }
    helix::ui::modal_confirm(
        lv_tr("Save offsets?"),
        // The one restart also commits the babystep; say so in the words the
        // Controls and header saves use.
        helix::zoffset::folds_global(facts)
            ? lv_tr("This will save the Z-offset and restart Klipper to write the configuration. "
                    "The printer will briefly disconnect.")
            : lv_tr("This writes the tool offsets to the printer's config and restarts Klipper, "
                    "which takes a few seconds. Until then they apply only to this session."),
        ModalSeverity::Warning, lv_tr("Save"),
        []() { get_global_tool_offset_cal_panel().send_save(); });
}

void ToolOffsetCalibrationPanel::send_save() {
    auto* api = get_moonraker_api();
    if (!api) {
        NOTIFY_ERROR("{}", lv_tr("No printer connection"));
        return;
    }
    helix::PrinterState& ps = get_printer_state();
    // Read the facts here rather than trust what save_offsets() saw: a
    // reconnect while the confirmation was up re-seeds the baselines, and a
    // save with nothing left to write sends no gcode while still reporting
    // success. The same three facts the header and Controls saves use - the
    // SAVE_CONFIG this ends in restarts Klipper, which resets homing_origin,
    // so a pending machine-wide babystep is either applied and committed in
    // this same restart or silently lost by it, its pending delta still shown
    // in Controls for an adjustment that no longer exists.
    const helix::zoffset::SaveAvailability facts = helix::zoffset::current_save_availability();
    if (!helix::zoffset::folds_global(facts) && !facts.tools_dirty) {
        spdlog::info("[ToolOffsetCal] Nothing left to save");
        return;
    }
    lv_subject_set_string(&status_, lv_tr("Saving offsets..."));
    helix::zoffset::save_dirty_offsets(
        api, save_watch_, ps.profile_state().z_offset_save_strategy(), ps.get_discovery(),
        helix::zoffset::folds_global(facts),
        object_lifetime_.bg_cb("ToolOffsetCal::saved",
                               [this, api, tools_saved = facts.tools_dirty]() {
                                   last_error_.clear();
                                   // A save of only the machine-wide Z adjustment calibrated no
                                   // tool.
                                   if (tools_saved) {
                                       record_tool_offsets_run(api);
                                   }
                                   lv_subject_set_string(&status_, lv_tr("Offsets saved"));
                                   NOTIFY_SUCCESS("{}", lv_tr("Tool offsets saved"));
                               }),
        object_lifetime_.bg_cb("ToolOffsetCal::save_failed",
                               [this](const std::string& error) {
                                   // Held, not just shown: on_activate() rewrites
                                   // the status line, so a failure the user walked
                                   // away from would otherwise read "Ready".
                                   last_error_ = error;
                                   lv_subject_set_string(&status_, error.c_str());
                                   NOTIFY_ERROR("{}", error);
                               }),
        &ps);
}

// ROWS FOLLOW TOOLSTATE

void ToolOffsetCalibrationPanel::on_tools_changed() {
    // The macro's SET_TOOL_PARAMETER writes land here mid-run, so the rows
    // fill in as it goes. The repaint is only for a visible panel:
    // on_activate() redraws every row from ToolState when it comes back (as
    // the bed mesh panel stops its renderer while hidden and reloads on
    // return).
    if (is_visible()) {
        refresh_rows();
    }
}

// ADVANCED-PANEL ROW ENTRY

namespace {

/// A finished printer-prompt run's offsets, one line per head, in the U1 flow's form.
std::string results_text(const std::vector<cal::HeadOffset>& offsets) {
    std::string text = lv_tr("Put the build plate back on the bed.");
    for (const cal::HeadOffset& head : offsets) {
        const std::string label = helix::ui::active_head_name_label_for_tool(head.tool);
        text += fmt::format("\n{}:  X {:+.3f}  Y {:+.3f}  Z {:+.3f}", label, head.x_um / 1000.0,
                            head.y_um / 1000.0, head.z_um / 1000.0);
        if (head.reference && head.skipped) {
            text += fmt::format("  ({})", lv_tr("reference, previous measurement"));
        } else if (head.reference) {
            text += fmt::format("  ({})", lv_tr("reference"));
        } else if (head.skipped) {
            text += fmt::format("  ({})", lv_tr("previous measurement"));
        }
    }
    return text;
}

/// How long after a run's completion its results may still arrive. The printer
/// echoes them in the same command, right behind the completion sentence.
constexpr uint32_t kResultsGraceMs = 2000;

/// Bumped by every completion. Results answer the latest completion, and a
/// completion at or before the latest one that brought results stands its toast
/// down: the alert already says the run finished.
uint32_t s_completion = 0;
uint32_t s_completion_with_results = 0;

/// The printer-prompt run the screen follows, from its first narrated step
/// until it completes. It holds the machine as any run the app starts does
/// (MachineBusyToken): the E-stop shows and the display stays awake, so the
/// progress toasts are not hidden behind a screen saver.
///
/// A run that dies without its completion line ends on Klipper's busy->idle
/// edge: the macro holds idle_timeout at "Printing" for as long as it runs.
/// A printer that never reported "Printing" for the run ends it after
/// kRunSilenceLimit without a step, the parser's own bound.
class PromptRunHold {
  public:
    ~PromptRunHold() {
        idle_observer_.reset();
    }

    /// A step of the run arrived: hold, and restart the silence backstop.
    void on_step() {
        busy_.acquire();
        const auto limit_ms = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(cal::kRunSilenceLimit).count());
        backstop_.begin(limit_ms, [this]() {
            spdlog::warn("[ToolOffsetCal] Printer-prompt run silent for {} min; releasing its hold",
                         cal::kRunSilenceLimit.count());
            release();
        });
        if (idle_observer_) {
            return;
        }
        seen_printing_ = false;
        helix::PrinterState& ps = get_printer_state();
        std::shared_ptr<bool> lifetime;
        lv_subject_t* idle = ps.calibration_state().get_idle_timeout_printing_subject(lifetime);
        idle_observer_ = helix::ui::observe<int>(
            idle, this,
            [](PromptRunHold* self, int) {
                // observe<int> defers through the UpdateQueue: read the subject
                // now, as the panel's own idle wait does.
                const bool printing =
                    lv_subject_get_int(get_printer_state()
                                           .calibration_state()
                                           .get_idle_timeout_printing_subject()) == 1;
                if (printing) {
                    self->seen_printing_ = true;
                } else if (self->seen_printing_) {
                    spdlog::info("[ToolOffsetCal] Printer went idle during a printer-prompt run; "
                                 "releasing its hold");
                    self->release();
                }
            },
            lifetime);
    }

    /// The run is over.
    void release() {
        backstop_.end();
        busy_.reset();
        seen_printing_ = false;
        // Last: this may run inside the observer's own deferred callback.
        idle_observer_.reset();
    }

    [[nodiscard]] lv_timer_t* backstop_timer() const {
        return backstop_.pending_timer();
    }

  private:
    MachineBusyToken busy_;
    OperationTimeoutGuard backstop_;
    ObserverGuard idle_observer_;
    bool seen_printing_ = false;
};

PromptRunHold& prompt_run_hold() {
    return helix::lazy_global<PromptRunHold>("ToolOffsetPromptRunHold");
}

/// A step holds the run; its completion ends it, as does the parser giving it
/// up. A refusal answers a start and joins no run, and the results follow a
/// completion.
void follow_prompt_run(cal::ProgressEvent::Kind kind) {
    switch (kind) {
    case cal::ProgressEvent::Kind::Started:
    case cal::ProgressEvent::Kind::Skipped:
    case cal::ProgressEvent::Kind::Measured:
        prompt_run_hold().on_step();
        break;
    case cal::ProgressEvent::Kind::Complete:
        prompt_run_hold().release();
        break;
    case cal::ProgressEvent::Kind::Ended:
        // Posted, so it can land after teardown: never rebuild the hold for it.
        if (auto* hold = helix::lazy_global_if_exists<PromptRunHold>()) {
            hold->release();
        }
        break;
    case cal::ProgressEvent::Kind::Refused:
    case cal::ProgressEvent::Kind::Results:
    case cal::ProgressEvent::Kind::Saved:
        break;
    }
}

/// A printer-prompt calibration has no panel; its steps surface as toasts, and
/// its results in one alert. The completion toast waits out kResultsGraceMs and
/// shows only when no results came, since the alert says the same thing.
void show_calibration_progress(const cal::ProgressEvent& event) {
    const std::string target = event.station
                                   ? std::string(lv_tr("Station"))
                                   : helix::ui::active_head_name_label_for_tool(event.tool);
    follow_prompt_run(event.kind);
    switch (event.kind) {
    case cal::ProgressEvent::Kind::Started:
        NOTIFY_INFO("{}", fmt::format(fmt::runtime(lv_tr("Measuring {}")), target));
        break;
    case cal::ProgressEvent::Kind::Measured:
        if (event.x_um && event.y_um && event.z_um) {
            NOTIFY_INFO(
                "{}", fmt::format(fmt::runtime(lv_tr("{} measured: X {:.3f} Y {:.3f} Z {:.3f} mm")),
                                  target, *event.x_um / 1000.0, *event.y_um / 1000.0,
                                  *event.z_um / 1000.0));
        }
        break;
    case cal::ProgressEvent::Kind::Complete: {
        record_tool_offsets_run(get_moonraker_api());
        const uint32_t completion = ++s_completion;
        helix::run_after_ms(kResultsGraceMs, [completion] {
            if (s_completion_with_results < completion) {
                NOTIFY_SUCCESS("{}", lv_tr("Tool offset calibration complete"));
            }
        });
        break;
    }
    case cal::ProgressEvent::Kind::Skipped:
        break;
    case cal::ProgressEvent::Kind::Results:
        s_completion_with_results = s_completion;
        if (!event.offsets.empty()) {
            helix::ui::modal_alert(lv_tr("Tool Offsets Measured"),
                                   results_text(event.offsets).c_str(), ModalSeverity::Info,
                                   lv_tr("Done"));
        }
        break;
    case cal::ProgressEvent::Kind::Refused:
        if (ToolOffsetCalibrationPanel* run = running_panel()) {
            run->on_run_refused(event.text);
        }
        break;
    case cal::ProgressEvent::Kind::Saved:
        // No toast: the macro shows its own messages.
        record_tool_offsets_run(get_moonraker_api());
        break;
    case cal::ProgressEvent::Kind::Ended:
        break;
    }
}

/// Send a PrinterPrompt procedure's gcode. The printer's prompt confirms and
/// runs it; the panel could follow none of it.
void send_prompt_procedure(const std::string& gcode) {
    if (gcode.empty()) {
        return;
    }
    MachineGcode cmd;
    cmd.gcode = gcode;
    cmd.log_name = gcode;
    cmd.display_name = lv_tr("Tool Offsets");
    helix::calibration::start_held_calibration_gcode(get_moonraker_api(), cmd,
                                                     /*needs_home=*/false, "[ToolOffsetCal]");
}

} // namespace

void init_tool_offset_row_handler() {
    cal::set_progress_sink(show_calibration_progress);
    register_xml_callbacks({
        {"on_tool_offset_row_clicked",
         [](lv_event_t*) { open_tool_offset_cal_panel(lv_screen_active()); }},
    });
}

lv_timer_t* prompt_run_backstop_for_test() {
    return prompt_run_hold().backstop_timer();
}

ToolOffsetCalibrationPanel& get_global_tool_offset_cal_panel() {
    return helix::lazy_global<ToolOffsetCalibrationPanel>("ToolOffsetCalibrationPanel");
}

void open_tool_offset_cal_panel(lv_obj_t* parent_screen) {
    const cal::Procedure procedure = cal::resolve_procedure(get_printer_state().get_discovery());
    switch (procedure.kind) {
    case cal::ProcedureKind::GuidedFlow: {
        const GuidedDeviceFlow* flow = find_guided_device_flow(procedure.flow_id);
        if (flow && flow->start) {
            flow->start(lv_tr("Tool Offsets"));
        } else {
            spdlog::warn("[ToolOffsetCal] Guided flow '{}' is not registered", procedure.flow_id);
        }
        return;
    }
    case cal::ProcedureKind::PrinterPrompt: {
        // A macro that can leave heads out asks which to measure first. The
        // picker's rows are the backend's heads; with none known yet (no
        // backend, or one still discovering) the bare macro measures them all.
        AmsBackend* backend = AmsState::instance().get_backend();
        if (procedure.subset_heads > 0 && backend &&
            !read_filament_head_view(backend, get_printer_state()).heads.empty()) {
            HeadPickerOverlay::show_owned(
                HeadPickOp::CalibrateOffsets, [procedure](const std::vector<HeadPickRow>& chosen) {
                    std::vector<int> heads;
                    heads.reserve(chosen.size());
                    for (const HeadPickRow& row : chosen) {
                        heads.push_back(row.head);
                    }
                    send_prompt_procedure(cal::subset_gcode(procedure, heads));
                });
            return;
        }
        send_prompt_procedure(procedure.gcode);
        return;
    }
    case cal::ProcedureKind::Panel:
    case cal::ProcedureKind::None:
        // With nothing to run, the panel itself says so (begin_run()).
        get_global_tool_offset_cal_panel().show(parent_screen);
        return;
    }
}

} // namespace helix::ui

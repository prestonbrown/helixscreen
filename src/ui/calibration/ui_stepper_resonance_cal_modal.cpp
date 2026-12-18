// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_stepper_resonance_cal_modal.h"

#include "ui_calibration_holds.h"
#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"

#include "app_globals.h"
#include "bed_plate_context.h"
#include "display_numbering.h"
#include "macro_executor.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "stepper_resonance_calibration.h"
#include "tool_state.h"

#include <spdlog/spdlog.h>

#include <lvgl.h>
#include <memory>
#include <string>

namespace helix::ui {

namespace cal = helix::stepper_resonance_cal;

namespace {

/// Rpc ceiling: the sweep makes a few hundred moves per motor, and a per-tool
/// routine adds a tool change. A restarting routine's expiry is absorbed as
/// its restart (classify_macro_rpc_failure).
constexpr uint32_t kCalibrationTimeoutMs = 20 * 60 * 1000;

std::string confirm_message(const cal::Procedure& procedure) {
    std::string message =
        lv_tr("The printer moves the toolhead and measures its motors. Clear the bed first.");
    if (procedure.restarts_klipper) {
        message += " ";
        message += lv_tr("It saves the result and restarts Klipper when it finishes.");
    }
    return message;
}

/// Owns nothing: the row's follow-ups reach only global state.
AsyncLifetimeGuard s_row_lifetime;

void confirm_stepper_resonance_cal() {
    const cal::Procedure procedure = cal::resolve(get_printer_state().get_discovery());
    if (!procedure.present()) {
        return;
    }
    const std::string message = confirm_message(procedure);
    const size_t tools = helix::ToolState::instance().tools().size();
    if (procedure.per_tool && tools > 1) {
        if (!StepperResonanceCalModal::show_owned(tools, message.c_str())) {
            NOTIFY_ERROR(lv_tr("Failed to show confirmation dialog"));
        }
        return;
    }
    // The one question before the machine moves; Start also marks the bed cleared.
    helix::confirm_calibration_start(lv_tr(cal::entry_name()), message, lv_tr("Start"),
                                     s_row_lifetime.token(),
                                     []() { start_stepper_resonance_cal(0); });
}

/// The firmware keeps a saved switch and a calibration backs it: the row
/// offers the switch before a new calibration.
bool offers_saved_switch() {
    PrinterState& ps = get_printer_state();
    return !cal::saved_switch_gcode(ps.get_discovery(), true).empty() &&
           ps.capabilities_state().motor_compensation_calibrated();
}

void on_row_clicked(lv_event_t*) {
    if (!cal::resolve(get_printer_state().get_discovery()).present()) {
        return;
    }
    if (offers_saved_switch()) {
        if (!MotorCompensationModal::show_owned()) {
            NOTIFY_ERROR(lv_tr("Failed to show dialog"));
        }
        return;
    }
    confirm_stepper_resonance_cal();
}

void on_compensation_toggled(lv_event_t* e) {
    auto* sw = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    const bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    MachineGcode cmd;
    cmd.gcode = cal::saved_switch_gcode(get_printer_state().get_discovery(), on);
    if (cmd.gcode.empty()) {
        return;
    }
    cmd.log_name = cmd.gcode;
    cmd.display_name = on ? lv_tr("Compensation on") : lv_tr("Compensation off");
    // The switch shows the printer's report again once the send is over, so a
    // refused send does not leave it showing a setting the printer lacks.
    cmd.on_finished = []() {
        lv_subject_notify(
            get_printer_state().capabilities_state().subject(Capability::MotorCompensationOn));
    };
    execute_machine_gcode(get_moonraker_api(), cmd, "[MotorCompensation]");
}

} // namespace

bool StepperResonanceCalModal::show_owned(size_t tool_count, const char* message) {
    const char* attrs[] = {"message", message, nullptr};
    auto modal = std::make_unique<StepperResonanceCalModal>(tool_count);
    if (!modal->show(lv_screen_active(), attrs)) {
        return false; // the unique_ptr frees the never-shown instance
    }
    lv_obj_t* backdrop = modal->backdrop();
    ModalStack::instance().assume_ownership(backdrop, std::move(modal));
    return true;
}

void StepperResonanceCalModal::on_show() {
    wire_ok_button("btn_primary");
    wire_cancel_button("btn_secondary");

    lv_obj_t* dropdown = find_widget("tool_dropdown");
    if (!dropdown) {
        return;
    }
    // One row per physical head, so the label shown and the tool sent
    // (on_ok()) come from the same head.
    const auto& heads = helix::ToolState::instance().physical_heads();
    std::string options;
    for (const helix::PhysicalHead& head : heads) {
        if (!options.empty()) {
            options += "\n";
        }
        options += active_head_name_label(helix::ToolState::instance().head_identity(head));
    }
    if (options.empty()) {
        for (size_t i = 0; i < tool_count_; ++i) {
            options += (i > 0 ? "\n" : "") + active_head_name_label_for_tool(static_cast<int>(i));
        }
    }
    lv_dropdown_set_options(dropdown, options.c_str());
    lv_dropdown_set_selected(dropdown, 0);
}

void StepperResonanceCalModal::on_ok() {
    lv_obj_t* dropdown = find_widget("tool_dropdown");
    const int row = dropdown ? static_cast<int>(lv_dropdown_get_selected(dropdown)) : 0;
    const auto& heads = helix::ToolState::instance().physical_heads();
    // The tool the chosen head holds: tool N on a changer, whose heads are its tools.
    const int tool = row >= 0 && row < static_cast<int>(heads.size()) &&
                             !heads[static_cast<size_t>(row)].tool_indices.empty()
                         ? heads[static_cast<size_t>(row)].tool_indices.front()
                         : row;
    hide();
    // The dialog asked for a clear bed, so nothing asks again.
    mark_bed_cleared();
    start_stepper_resonance_cal(tool);
}

bool MotorCompensationModal::show_owned() {
    auto modal = std::make_unique<MotorCompensationModal>();
    if (!modal->show(lv_screen_active(), nullptr)) {
        return false;
    }
    lv_obj_t* backdrop = modal->backdrop();
    ModalStack::instance().assume_ownership(backdrop, std::move(modal));
    return true;
}

void MotorCompensationModal::on_show() {
    wire_ok_button("btn_primary");
    wire_cancel_button("btn_secondary");
}

void MotorCompensationModal::on_ok() {
    hide();
    confirm_stepper_resonance_cal();
}

void start_stepper_resonance_cal(int tool) {
    const PrinterDiscovery& hw = get_printer_state().get_discovery();
    const cal::Procedure procedure = cal::resolve(hw);
    MachineGcode cmd;
    cmd.gcode = cal::calibrate_gcode(hw, tool);
    if (cmd.gcode.empty()) {
        spdlog::warn("[StepperResonanceCal] Nothing to send for tool {}", tool);
        return;
    }
    cmd.log_name = procedure.name;
    cmd.display_name = lv_tr(cal::entry_name());
    cmd.host_effect =
        procedure.restarts_klipper ? MacroHostEffect::Restarts : MacroHostEffect::None;
    cmd.timeout_ms = kCalibrationTimeoutMs;
    helix::calibration::start_held_calibration_gcode(get_moonraker_api(), cmd, procedure.needs_home,
                                                     "[StepperResonanceCal]");
}

void init_stepper_resonance_cal_row_handler() {
    register_xml_callbacks({{"on_stepper_resonance_cal_clicked", on_row_clicked},
                            {"on_motor_compensation_toggled", on_compensation_toggled}});
}

} // namespace helix::ui

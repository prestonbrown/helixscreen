// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_lock_reason.h"

#include "ui_toast_manager.h"

#include "ams_backend.h"
#include "ams_error.h"
#include "ams_state.h"
#include "app_globals.h"
#include "connection_state.h"
#include "filament_op_execute.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "klippy_state.h"
#include "lvgl/src/others/translation/lv_translation.h"
#include "print_lifecycle_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "tool_change_request.h"
#include "toolhead_homing.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>
#include <vector>

namespace helix::ui {
namespace {

constexpr uint32_t kToastMs = 3000;

using Reason = std::optional<LockReason>;

/// The refusal a late tap on the same control gets, in the same words.
Reason from_refusal(const AmsError& refusal) {
    if (refusal.success()) {
        return std::nullopt;
    }
    return LockReason{refusal.user_msg, refusal.suggestion};
}

bool is_set(lv_subject_t* subject) {
    return lv_subject_get_int(subject) != 0;
}

Reason busy() {
    return LockReason{lv_tr("Operation already in progress"),
                      lv_tr("Wait for the current operation to complete")};
}

// One function per row. Each confirms from live state that its condition is true,
// because an "a or b" binding names both subjects whichever of them holds it.

Reason connection(lv_subject_t* /*subject*/) {
    auto& net = get_printer_state().network_state();
    if (lv_subject_get_int(net.get_printer_connection_state_subject()) !=
        static_cast<int>(ConnectionState::CONNECTED)) {
        return from_refusal(AmsErrorHelper::not_connected());
    }
    if (lv_subject_get_int(net.get_klippy_state_subject()) !=
        static_cast<int>(KlippyState::READY)) {
        return LockReason{lv_tr("Klipper is not ready."), ""};
    }
    return std::nullopt;
}

Reason machine_held(lv_subject_t* /*subject*/) {
    const auto& print = get_printer_state().print_state();
    if (print.spool_latch_active()) {
        return from_refusal(spools_on_bed_refusal());
    }
    if (job_holds_machine(print.get_print_lifecycle())) {
        return from_refusal(AmsErrorHelper::busy_with_print());
    }
    if (const char* activity = print.motion_holding_firmware_activity()) {
        return from_refusal(firmware_busy_refusal(activity));
    }
    return std::nullopt;
}

Reason jog(lv_subject_t* /*subject*/) {
    return from_refusal(user_jog_refusal(get_printer_state()));
}

Reason tool_change(lv_subject_t* subject) {
    if (!is_set(subject)) {
        return std::nullopt;
    }
    ToolChangeInputs in = tool_change_inputs(get_printer_state(), -1);
    in.already_active = false;
    return from_refusal(decide_tool_change(in).refusal);
}

bool filament_system_busy() {
    AmsBackend* backend = AmsState::instance().get_backend();
    return backend && backend->get_system_info().is_busy();
}

Reason save_z_offset(lv_subject_t* subject) {
    if (!is_set(subject)) {
        return std::nullopt;
    }
    // A filament operation blocks every save; a print only the machine-wide one.
    const auto action =
        static_cast<AmsAction>(lv_subject_get_int(AmsState::instance().get_ams_action_subject()));
    return ams_action_holds_system(action) ? busy() : machine_held(subject);
}

/// @p load: Load answers to a narrower print gate than Unload. An empty or already
/// loaded lane greys these too and has no words here.
template <bool load> Reason filament_op(lv_subject_t* subject) {
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!is_set(subject) || !backend) {
        return std::nullopt;
    }
    auto& printer = get_printer_state();
    if (!load || print_blocks_load_now(backend, printer)) {
        const Reason print = from_refusal(tool_change_print_refusal(
            printer.print_state().get_print_lifecycle(), backend->paused_refuses_filament_ops()));
        if (print) {
            return print;
        }
    }
    return filament_system_busy() ? busy() : std::nullopt;
}

template <Axis axis> Reason unhomed(lv_subject_t* /*subject*/) {
    if (axis_is_homed(get_printer_state(), axis)) {
        return std::nullopt;
    }
    return LockReason{lv_tr("Home the printer first"), ""};
}

Reason operation(lv_subject_t* subject) {
    return is_set(subject) ? busy() : std::nullopt;
}

Reason cold_nozzle(lv_subject_t* subject) {
    return is_set(subject) ? Reason(LockReason{lv_tr("Nozzle too cold to extrude"), ""})
                           : std::nullopt;
}

Reason z_limit(lv_subject_t* subject) {
    return is_set(subject) ? Reason(LockReason{lv_tr("Z is at the end of its travel"), ""})
                           : std::nullopt;
}

Reason motors_off(lv_subject_t* subject) {
    return is_set(subject) ? std::nullopt
                           : Reason(LockReason{lv_tr("The motors are already off"), ""});
}

struct Row {
    const char* subject;
    Reason (*reason)(lv_subject_t*);
};

/// In order of priority: what the user has to deal with first comes first.
constexpr Row kRows[] = {
    {"nav_buttons_enabled", connection},
    {"printer_connection_state", connection},
    {"moonraker_connection_state", connection},
    {"machine_motion_blocked", machine_held},
    {"user_jog_blocked", jog},
    {"tool_switcher_change_blocked", tool_change},
    {"z_offset_save_motion_blocked", save_z_offset},
    {"filament_load_disabled", filament_op<true>},
    {"filament_unload_disabled", filament_op<false>},
    {"motion_x_homed", unhomed<Axis::X>},
    {"motion_y_homed", unhomed<Axis::Y>},
    {"motion_z_homed", unhomed<Axis::Z>},
    {"controls_operation_in_progress", operation},
    {"filament_operation_in_progress", operation},
    {"idle_timeout_printing", operation},
    {"filament_change_needs_heat", cold_nozzle},
    {"filament_safety_warning_visible", cold_nozzle},
    {"motion_z_up_blocked", z_limit},
    {"motion_z_down_blocked", z_limit},
    {"motors_enabled", motors_off},
};

void on_pointer_clicked(lv_event_t* e) {
    auto* obj = static_cast<lv_obj_t*>(lv_event_get_param(e));
    if (!obj || !lv_obj_has_state(obj, LV_STATE_DISABLED)) {
        return;
    }
    if (const Reason reason = lock_reason(obj)) {
        // Queued by the toast manager: nothing is created inside the input read. A
        // repeat tap restarts the visible toast's timer instead of stacking.
        ToastManager::instance().show_with_detail(ToastSeverity::INFO, reason->message.c_str(),
                                                  reason->detail.c_str(), kToastMs);
    } else {
        const char* name = lv_obj_get_name(obj);
        spdlog::debug("[LockReason] No reason known for '{}'", name ? name : "unnamed");
    }
}

} // namespace

std::optional<LockReason> lock_reason(lv_obj_t* obj) {
    std::vector<const lv_subject_t*> holders;
    // A control disabled from C++ has no binding: the nearest disabled container speaks for it.
    for (; obj && holders.empty(); obj = lv_obj_get_parent(obj)) {
        lv_xml_obj_foreach_state_holder(
            obj, LV_STATE_DISABLED,
            [](const lv_subject_t* subject, void* out) {
                static_cast<std::vector<const lv_subject_t*>*>(out)->push_back(subject);
            },
            &holders);
    }
    if (holders.empty()) {
        return std::nullopt;
    }
    for (const Row& row : kRows) {
        // Looked up on every tap: a printer switch replaces the subject under a name.
        lv_subject_t* subject = lv_xml_find_subject(nullptr, row.subject);
        if (!subject || std::find(holders.begin(), holders.end(), subject) == holders.end()) {
            continue;
        }
        if (Reason reason = row.reason(subject)) {
            return reason;
        }
    }
    return std::nullopt;
}

void explain_locked_taps(lv_indev_t* pointer) {
    if (!pointer) {
        return;
    }
    lv_indev_remove_event_cb_with_user_data(pointer, on_pointer_clicked, nullptr);
    lv_indev_add_event_cb(pointer, on_pointer_clicked, LV_EVENT_CLICKED, nullptr);
}

} // namespace helix::ui

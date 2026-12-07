// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_manual_pull_prompt.h"

#include "ui_error_reporting.h"
#include "ui_guided_load_modal.h"

#include "ams_backend.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/static_subject_registry.h"
#include "filament_sensor_manager.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "standard_macros.h"

#include <spdlog/spdlog.h>

#include <optional>
#include <string>

namespace {

/// Held file-static rather than on an owner because the two surfaces that arm
/// this (FilamentPanel, AmsOperationSidebar) have different lifetimes and either
/// may be gone by the time the sensor edge lands.
ObserverGuard s_toolhead_observer;
bool s_armed = false;
bool s_registered = false;

/// Toolhead-detected subject values. -1 is "this printer has no such sensor",
/// which is a third answer and not a synonym for 0.
constexpr int kToolheadClear = 0;
constexpr int kToolheadDetected = 1;

void fire(const char* via) {
    // Disarm BEFORE notifying. NOTIFY_* is synchronous, and tearing the observer
    // down first is what stops a second edge arriving mid-toast from doubling it.
    helix::ui::disarm_manual_pull_prompt();
    spdlog::info("[ManualPull] Filament clear of the toolhead (via {}) — prompting manual removal",
                 via);
    NOTIFY_INFO(lv_tr("Filament is clear of the toolhead. Pull it out the rest of the way."));
}

} // namespace

namespace helix::ui {

void disarm_manual_pull_prompt() {
    s_armed = false;
    s_toolhead_observer.reset();
}

void arm_manual_pull_prompt() {
    disarm_manual_pull_prompt();

    auto& sensors = FilamentSensorManager::instance();
    lv_subject_t* toolhead = sensors.get_toolhead_detected_subject();
    s_armed = true;

    // Only worth watching when the sensor currently SEES filament. Anything else
    // (already clear, or no sensor at all) can produce no meaningful 1 -> 0 edge,
    // and observe<int> fires once on registration — hooking it up in those
    // states would toast immediately, before the retract has moved anything.
    const bool watchable = toolhead && lv_subject_get_int(toolhead) == kToolheadDetected;
    if (watchable) {
        s_toolhead_observer = observe<int>(
            toolhead, &sensors,
            [](FilamentSensorManager*, int detected) {
                if (detected == kToolheadClear) {
                    fire("toolhead sensor");
                }
            },
            sensors.subjects_lifetime());
    }

    if (!s_registered) {
        s_registered = true;
        StaticSubjectRegistry::instance().register_deinit("ManualPullPrompt", []() {
            disarm_manual_pull_prompt();
            s_registered = false;
            spdlog::trace("[ManualPull] Observers released");
        });
    }

    spdlog::debug("[ManualPull] Armed (toolhead sensor {})",
                  watchable ? "watching" : "unavailable — will prompt on completion");
}

void manual_pull_unload_finished() {
    if (!s_armed) {
        return;
    }
    fire("unload complete");
}

bool notify_if_filament_op_unavailable(const AmsBackend* backend, int slot, bool load) {
    if (!backend) {
        return false;
    }
    std::optional<int> head = slot >= 0 ? backend->head_for_slot(slot) : std::nullopt;
    if (slot < 0) {
        head = backend->filament_head_count() == 1
                   ? std::optional<int>(0)
                   : backend->head_for_slot(backend->get_system_info().current_slot);
    }
    if (!head) {
        return false;
    }
    const HeadFilamentOps ops = backend->head_filament_ops(*head);
    if ((load ? ops.load : ops.unload) == FilamentOpSupport::Automatic) {
        return false;
    }
    // A macro the user chose in Standard Macros is the op's implementation, and
    // the planner dispatches it ahead of the backend (#2067).
    const auto& macro = StandardMacros::instance().get(load ? StandardMacroSlot::LoadFilament
                                                            : StandardMacroSlot::UnloadFilament);
    if (macro.get_source() == MacroSource::CONFIGURED) {
        return false;
    }
    // During a job the guided load is refused (its heat and extrusion would be the
    // job's), so a paused reload gets the reason instead: load it by hand.
    if (load && ops.guided_hand_load &&
        !job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
        spdlog::info("[ManualPull] Load on head {} is a hand push here: opening the manual load",
                     *head);
        GuidedLoadModal::show_manual(slot);
        return true;
    }
    const std::string& reason = load ? ops.load_reason : ops.unload_reason;
    spdlog::info("[ManualPull] {} on head {} is not automatic here — telling the user, sending "
                 "nothing",
                 load ? "Load" : "Unload", *head);
    if (!reason.empty()) {
        NOTIFY_INFO("{}", reason);
    }
    return true;
}

} // namespace helix::ui

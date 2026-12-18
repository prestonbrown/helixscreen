// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file usage_actions.h
 * @brief Counts of feature use, from a fixed list, for the panel_usage report
 *
 * Each entry is one thing a person did with a feature ("a First-Layer Coach
 * run started"), counted and never described: no names, values or text ride
 * along. TelemetryManager reports the counts in panel_usage's
 * `feature_actions` map and subtracts what it reported, so each report holds
 * only its own window.
 *
 * Header-only so every build counts without a link dependency, the ESP32
 * firmware included (which never sends them). count() is a relaxed atomic add:
 * any thread, no LVGL.
 *
 * The keys are mirrored by USAGE_ACTIONS in
 * server/telemetry-worker/src/schema.ts; a contract test holds the two equal.
 */

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

// X(enumerator, "key"). Keys are [a-z0-9_]{1,32} and never change once sent.
#define HELIX_USAGE_ACTIONS(X)                                                                     \
    X(CoachRunStarted, "coach_run_started")                                                        \
    X(CoachResultShown, "coach_result_shown")                                                      \
    X(CoachResultSaved, "coach_result_saved")                                                      \
    X(PaTowerStarted, "pa_tower_started")                                                          \
    X(BeltTensionCompared, "belt_tension_compared")                                                \
    X(CalibrationRunStarted, "calibration_run_started")                                            \
    X(DryerStartedAms, "dryer_started_ams")                                                        \
    X(DryerStartedChamber, "dryer_started_chamber")                                                \
    X(DryerStartedBed, "dryer_started_bed")                                                        \
    X(SpoolTagPaired, "spool_tag_paired")                                                          \
    X(SpoolLabelPrinted, "spool_label_printed")                                                    \
    X(SpoolLabelFailed, "spool_label_failed")                                                      \
    X(FilamentMappingConfirmed, "filament_mapping_confirmed")                                      \
    X(FilamentPurge, "filament_purge")                                                             \
    X(FilamentLoadUi, "filament_load_ui")                                                          \
    X(FilamentUnloadUi, "filament_unload_ui")                                                      \
    X(SlotEditSaved, "slot_edit_saved")                                                            \
    X(HomeLayoutEdited, "home_layout_edited")                                                      \
    X(PlrRecoveryOffered, "plr_recovery_offered")                                                  \
    X(PlrRecoveryResumed, "plr_recovery_resumed")                                                  \
    X(PlrRecoveryGuidedStarted, "plr_recovery_guided_started")                                     \
    X(PlrRecoveryGuidedResumed, "plr_recovery_guided_resumed")                                     \
    X(PlrRecoveryDiscarded, "plr_recovery_discarded")                                              \
    X(PrinterSwitched, "printer_switched")                                                         \
    X(ReprintFromStatus, "reprint_from_status")                                                    \
    X(ReprintFromHistory, "reprint_from_history")                                                  \
    X(JobQueueAdded, "job_queue_added")                                                            \
    X(JobQueueStarted, "job_queue_started")                                                        \
    X(ExcludeObjectDuringPrint, "exclude_object_during_print")                                     \
    X(ExcludeObjectBeforeStart, "exclude_object_before_start")                                     \
    X(TimelapsePlayed, "timelapse_played")                                                         \
    X(MacroRunPanel, "macro_run_panel")                                                            \
    X(MacroRunHome, "macro_run_home")                                                              \
    X(ConsoleCommandSent, "console_command_sent")                                                  \
    X(HostTerminalSession, "host_terminal_session")                                                \
    X(ThemeSaved, "theme_saved")                                                                   \
    X(HelixPluginInstalled, "helix_plugin_installed")                                              \
    X(WebSetupLayoutApplied, "web_setup_layout_applied")                                           \
    X(WebSetupSettingsApplied, "web_setup_settings_applied")                                       \
    X(WebSetupMaterialsApplied, "web_setup_materials_applied")                                     \
    X(WebSetupThemeSaved, "web_setup_theme_saved")                                                 \
    X(WebSetupZOffsetApplied, "web_setup_zoffset_applied")                                         \
    X(WebSetupDevicesApplied, "web_setup_devices_applied")                                         \
    X(WebSetupLedsApplied, "web_setup_leds_applied")                                               \
    X(WebSetupLabelsApplied, "web_setup_labels_applied")

namespace helix::usage {

enum class Action : uint8_t {
#define HELIX_USAGE_ACTION_ENUM(name, key) name,
    HELIX_USAGE_ACTIONS(HELIX_USAGE_ACTION_ENUM)
#undef HELIX_USAGE_ACTION_ENUM
};

inline constexpr std::array kActionKeys = {
#define HELIX_USAGE_ACTION_KEY(name, key) std::string_view{key},
    HELIX_USAGE_ACTIONS(HELIX_USAGE_ACTION_KEY)
#undef HELIX_USAGE_ACTION_KEY
};

inline constexpr size_t kActionCount = kActionKeys.size();

constexpr std::string_view key(Action a) {
    return kActionKeys[static_cast<size_t>(a)];
}

/// The action a report key names, or nullopt for a key not on the list.
constexpr std::optional<Action> action_for_key(std::string_view k) {
    for (size_t i = 0; i < kActionCount; ++i) {
        if (kActionKeys[i] == k) {
            return static_cast<Action>(i);
        }
    }
    return std::nullopt;
}

/// The counts not yet reported, one per action.
inline std::array<std::atomic<uint32_t>, kActionCount>& counters() {
    static std::array<std::atomic<uint32_t>, kActionCount> c{};
    return c;
}

/// Count one use of @p a. Any thread.
inline void count(Action a) {
    counters()[static_cast<size_t>(a)].fetch_add(1, std::memory_order_relaxed);
}

/// The unreported count of @p a.
inline uint32_t pending(Action a) {
    return counters()[static_cast<size_t>(a)].load(std::memory_order_relaxed);
}

/// Take @p n reported uses of @p a off its count; a use counted since the
/// report was read stays for the next one.
inline void consume(Action a, uint32_t n) {
    counters()[static_cast<size_t>(a)].fetch_sub(n, std::memory_order_relaxed);
}

} // namespace helix::usage

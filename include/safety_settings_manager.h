// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/subject.h"
#include "lvgl/lvgl.h"
#include "persisted_setting.h"
#include "subject_managed_panel.h"

namespace helix {

/// What the Advanced panel's Shutdown and Reboot rows act on when the screen
/// and the printer are different computers. Values are the dropdown's indexes.
enum class PowerTarget : int { Ask = 0, Printer = 1, Screen = 2 };

/**
 * @brief Domain-specific manager for safety settings
 *
 * Owns all safety-related LVGL subjects and persistence:
 * - estop_require_confirmation (0/1)
 * - estop_always_visible (0/1)
 * - cancel_escalation_enabled (0/1)
 * - cancel_escalation_timeout (dropdown index 0-3 -> 15/30/60/120s)
 * - macro_require_confirmation (0/1)
 * - allow_cold_extrude (0/1)
 * - tool_change_require_confirmation (0/1)
 * - motors_off_require_confirmation (0/1)
 * - power_require_confirmation (0/1)
 * - power_target (PowerTarget: 0=ask, 1=printer, 2=this screen)
 * - min_toast_severity (dropdown index 0=All / 1=Warnings & errors / 2=Errors only, #1213)
 *
 * Thread safety: Single-threaded, main LVGL thread only.
 */
class SafetySettingsManager {
  public:
    static SafetySettingsManager& instance();

    /// The static PersistedSetting table this manager is built from.
    static settings::TableView persisted_table();

    SafetySettingsManager(const SafetySettingsManager&) = delete;
    SafetySettingsManager& operator=(const SafetySettingsManager&) = delete;

    /** @brief Initialize LVGL subjects and load from Config */
    void init_subjects();

    /** @brief Deinitialize LVGL subjects (called by StaticSubjectRegistry) */
    void deinit_subjects();

    // GETTERS / SETTERS

    bool get_estop_require_confirmation() const {
        return settings_.get_bool(Key::EstopConfirm);
    }
    void set_estop_require_confirmation(bool require) {
        settings_.set(Key::EstopConfirm, require);
    }

    /** @brief Whether the E-Stop stays up while no job holds the machine */
    bool get_estop_always_visible() const {
        return settings_.get_bool(Key::EstopAlways);
    }
    void set_estop_always_visible(bool always) {
        settings_.set(Key::EstopAlways, always);
    }

    bool get_cancel_escalation_enabled() const {
        return settings_.get_bool(Key::CancelEscalation);
    }
    void set_cancel_escalation_enabled(bool enabled) {
        settings_.set(Key::CancelEscalation, enabled);
    }

    /** @brief Get cancel escalation timeout in seconds (15, 30, 60, or 120) */
    int get_cancel_escalation_timeout_seconds() const;

    /** @brief Set cancel escalation timeout in seconds (clamped to valid values) */
    void set_cancel_escalation_timeout_seconds(int seconds);

    /** @brief Whether macro runs require a confirmation modal */
    bool get_macro_require_confirmation() const {
        return settings_.get_bool(Key::MacroConfirm);
    }
    void set_macro_require_confirmation(bool require) {
        settings_.set(Key::MacroConfirm, require);
    }

    /** @brief Whether filament load/unload may run below min_extrude_temp (#978) */
    bool get_allow_cold_extrude() const {
        return settings_.get_bool(Key::AllowColdExtrude);
    }
    void set_allow_cold_extrude(bool allow) {
        settings_.set(Key::AllowColdExtrude, allow);
    }

    /** @brief Whether a tap that mounts another tool asks first */
    bool get_tool_change_require_confirmation() const {
        return settings_.get_bool(Key::ToolChangeConfirm);
    }
    void set_tool_change_require_confirmation(bool require) {
        settings_.set(Key::ToolChangeConfirm, require);
    }

    /** @brief Whether Disable Motors asks before releasing the steppers */
    bool get_motors_off_require_confirmation() const {
        return settings_.get_bool(Key::MotorsOffConfirm);
    }
    void set_motors_off_require_confirmation(bool require) {
        settings_.set(Key::MotorsOffConfirm, require);
    }

    /** @brief Whether the Advanced panel's Shutdown and Reboot rows ask first */
    bool get_power_require_confirmation() const {
        return settings_.get_bool(Key::PowerConfirm);
    }
    void set_power_require_confirmation(bool require) {
        settings_.set(Key::PowerConfirm, require);
    }

    /** @brief Whether a test print (cube, ring, tower) says how it prints and asks first */
    bool get_test_print_require_confirmation() const {
        return settings_.get_bool(Key::TestPrintConfirm);
    }
    void set_test_print_require_confirmation(bool require) {
        settings_.set(Key::TestPrintConfirm, require);
    }
    /** @brief Take the printer's own default, unless the user has chosen */
    void default_test_print_require_confirmation(bool require) {
        if (!settings_.stored(Key::TestPrintConfirm)) {
            settings_.show_default(Key::TestPrintConfirm, require ? 1 : 0);
        }
    }

    /** @brief Remote-screen power target for the Advanced Shutdown and Reboot rows */
    PowerTarget get_power_target() const {
        return static_cast<PowerTarget>(settings_.get(Key::PowerTarget));
    }
    void set_power_target(PowerTarget target) {
        settings_.set(Key::PowerTarget, static_cast<int>(target));
    }

    /** @brief Get the minimum toast severity index (0=All, 1=Warnings & errors, 2=Errors only) */
    int get_min_toast_severity() const;

    /** @brief Set the minimum toast severity index (updates subject + persists + pushes to the
     *         notification toast gate). #1213 */
    void set_min_toast_severity(int index);

    // SUBJECT ACCESSORS (for XML binding)

    /** @brief E-Stop confirmation subject (integer: 0=immediate, 1=require confirm) */
    lv_subject_t* subject_estop_require_confirmation() {
        return settings_.subject(Key::EstopConfirm);
    }

    /** @brief Always-show-E-Stop subject (integer: 0=only while a job runs, 1=always) */
    lv_subject_t* subject_estop_always_visible() {
        return settings_.subject(Key::EstopAlways);
    }

    /// Death signal for every subject above, for observers outside this manager.
    [[nodiscard]] SubjectLifetime get_subjects_lifetime() const {
        return subjects_.get_subjects_lifetime();
    }

    /** @brief Cancel escalation enabled subject (integer: 0=disabled, 1=enabled) */
    lv_subject_t* subject_cancel_escalation_enabled() {
        return settings_.subject(Key::CancelEscalation);
    }

    /** @brief Cancel escalation timeout subject (integer: dropdown index 0-3) */
    lv_subject_t* subject_cancel_escalation_timeout() {
        return &cancel_escalation_timeout_subject_;
    }

    /** @brief Macro confirmation subject (integer: 0=run immediately, 1=require confirm) */
    lv_subject_t* subject_macro_require_confirmation() {
        return settings_.subject(Key::MacroConfirm);
    }

    /** @brief Allow-cold-extrude subject (integer: 0=gate on temp, 1=always allow) */
    lv_subject_t* subject_allow_cold_extrude() {
        return settings_.subject(Key::AllowColdExtrude);
    }

    /** @brief Tool-change confirmation subject (integer: 0=change immediately, 1=confirm) */
    lv_subject_t* subject_tool_change_require_confirmation() {
        return settings_.subject(Key::ToolChangeConfirm);
    }

    /** @brief Test-print confirmation subject (integer: 0=print at once, 1=confirm) */
    lv_subject_t* subject_test_print_require_confirmation() {
        return settings_.subject(Key::TestPrintConfirm);
    }

    /** @brief Motors-off confirmation subject (integer: 0=disable at once, 1=confirm) */
    lv_subject_t* subject_motors_off_require_confirmation() {
        return settings_.subject(Key::MotorsOffConfirm);
    }

    /** @brief Shutdown/reboot confirmation subject (integer: 0=act at once, 1=confirm) */
    lv_subject_t* subject_power_require_confirmation() {
        return settings_.subject(Key::PowerConfirm);
    }

    /** @brief Power target subject (integer: PowerTarget dropdown index) */
    lv_subject_t* subject_power_target() {
        return settings_.subject(Key::PowerTarget);
    }

    /** @brief Minimum toast severity subject (integer: dropdown index 0/1/2, #1213) */
    lv_subject_t* subject_min_toast_severity() {
        return &min_toast_severity_subject_;
    }

  private:
    SafetySettingsManager();
    ~SafetySettingsManager() = default;

    enum class Key : uint8_t {
        EstopConfirm,
        EstopAlways,
        CancelEscalation,
        MacroConfirm,
        AllowColdExtrude,
        ToolChangeConfirm,
        MotorsOffConfirm,
        PowerConfirm,
        PowerTarget,
        TestPrintConfirm,
        COUNT
    };

    SubjectManager subjects_;
    settings::PersistedSettings<Key, static_cast<size_t>(Key::COUNT)> settings_;

    helix::Subject cancel_escalation_timeout_subject_{};
    helix::Subject min_toast_severity_subject_{};

    bool subjects_initialized_ = false;
};

} // namespace helix

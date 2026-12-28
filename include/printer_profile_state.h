// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/subject.h"
#include "pre_print_option.h"
#include "preprint_skip_wrappers.h"
#include "subject_managed_panel.h"

#include <lvgl.h>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace helix {

/**
 * @brief Z-offset calibration strategy — determines gcode commands for calibration and save
 *
 * Different printers need different approaches to calibrate and persist Z-offset.
 * FIRMWARE_MANAGED: HelixScreen offers no Save step; calibration applies SET_GCODE_OFFSET and
 * the firmware owns what happens next (FlashForge, ForgeX-mod and Artillery M1 persist it; the
 * Snapmaker U1 does not, see ZOffsetTuneHint). PROBE_CALIBRATE: standard Klipper
 * PROBE_CALIBRATE -> ACCEPT -> SAVE_CONFIG. ENDSTOP: Z_ENDSTOP_CALIBRATE -> ACCEPT ->
 * SAVE_CONFIG. ACCEPT stages the calibrated value; a baby-step save, which has no ACCEPT,
 * stages it with Z_OFFSET_APPLY_PROBE or Z_OFFSET_APPLY_ENDSTOP before SAVE_CONFIG.
 */
enum class ZOffsetCalibrationStrategy {
    PROBE_CALIBRATE,  ///< Standard Klipper: PROBE_CALIBRATE -> ACCEPT -> SAVE_CONFIG
    FIRMWARE_MANAGED, ///< No HelixScreen Save step: SET_GCODE_OFFSET, then the firmware's call
    ENDSTOP           ///< Endstop: Z_ENDSTOP_CALIBRATE -> ACCEPT -> SAVE_CONFIG
};

/**
 * @brief What Print Tune can truthfully say about a z-offset adjustment
 *
 * Published as the `z_offset_tune_hint` subject; the values are the XML's ref_values.
 */
enum class ZOffsetTuneHint {
    SAVE_ON_CONTROLS = 0,      ///< Temporary unless the user saves it (Save Z Offset)
    AUTO_SAVED = 1,            ///< The firmware or an installed module persists it
    TEMPORARY = 2,             ///< No save path: it lasts until the print ends
    TEMPORARY_TOOL_CHANGE = 3, ///< As TEMPORARY, and a tool change re-applies the head's own
                               ///< stored offset over it
    AUTO_SAVED_PER_HEAD = 4,   ///< The firmware saves it for the mounted head; the other heads
                               ///< keep their own
    SAVE_ALL_HEADS = 5,        ///< Applies to the mounted head until a tool change; a Save after
                               ///< the print folds it into the offset every head shares
};

/**
 * @brief Pick the tune hint from what is known about persistence
 *
 * @param strategy the save strategy (resolve_z_offset_save_strategy())
 * @param external_persistence an installed z-offset persistence provider is latched
 * @param db_persists the printer database does not say the firmware drops the offset
 *        (`z_offset_persists`, default true)
 * @param tool_change_resets the printer database's `tool_change_resets_z_offset`
 * @param save_enabled the user offers Z-offset saves on this printer
 *        (helix::zoffset::save_enabled()); off turns a Save step into no save path
 * @param per_head the firmware keeps a Z offset per head
 *        (helix::zoffset::firmware_applies_z_offset_per_head())
 */
ZOffsetTuneHint resolve_z_offset_tune_hint(ZOffsetCalibrationStrategy strategy,
                                           bool external_persistence, bool db_persists,
                                           bool tool_change_resets, bool save_enabled,
                                           bool per_head = false);

/**
 * @brief Pick the Z-offset calibration strategy for a printer
 *
 * A strategy the printer database names wins. Otherwise Z0 decides: a numeric
 * stepper_z position_endstop means Z homes on a switch, so the endstop holds Z0
 * and only Z_ENDSTOP_CALIBRATE / Z_OFFSET_APPLY_ENDSTOP move it, probe or not.
 * Without one, a probe is the Z endstop (PROBE_CALIBRATE). Klipper registers the
 * endstop commands only when that option is set (klippy/extras/manual_probe.py);
 * a delta has no [stepper_z] and registers only its own Z_OFFSET_APPLY_ENDSTOP,
 * so a delta without a probe gets FIRMWARE_MANAGED, whose commands every
 * kinematics has. No probe and no endstop reading on any other kinematics stays
 * ENDSTOP: Klipper requires position_endstop there, so the reading is late.
 *
 * @param db_strategy the database's `z_offset_calibration_strategy`, "" for none
 * @param z_position_endstop_numeric stepper_z position_endstop is a number
 * @param kinematics `[printer] kinematics`, "" while unknown
 */
ZOffsetCalibrationStrategy resolve_z_offset_calibration_strategy(std::string_view db_strategy,
                                                                 bool has_probe,
                                                                 bool z_position_endstop_numeric,
                                                                 std::string_view kinematics);

/**
 * @brief Pick where a Save writes the machine-wide Z offset
 *
 * The calibration strategy, except where the printer database names a save
 * target of its own (`z_offset_save`): a firmware that manages calibration
 * itself and yet keeps no adjustment ("probe" saves to the probe's z_offset,
 * "endstop" to stepper_z's position_endstop). An installed persistence provider
 * keeps FIRMWARE_MANAGED: it already saves the offset.
 *
 * @param calibration the resolved calibration strategy
 * @param db_save the database's `z_offset_save`, "" for none
 * @param external_persistence an installed z-offset persistence provider is latched
 */
ZOffsetCalibrationStrategy resolve_z_offset_save_strategy(ZOffsetCalibrationStrategy calibration,
                                                          std::string_view db_save,
                                                          bool external_persistence);

/**
 * @brief The printer type and what it decides: the pre-print option set and the
 *        z-offset calibration strategy
 *
 * The type comes from the printer database (detection, wizard, printer manager);
 * the option set is the database's, with runtime options (timelapse) synthesized
 * on top and firmware-held defaults overlaid. Inputs owned by other domains
 * (probe, exclude_object, timelapse availability) are passed in. Main thread only.
 */
class PrinterProfileState {
  public:
    PrinterProfileState() = default;
    PrinterProfileState(const PrinterProfileState&) = delete;
    PrinterProfileState& operator=(const PrinterProfileState&) = delete;

    void init_subjects(bool register_xml = true);
    void deinit_subjects();

    /// Forget the printer this state described: the plain members that
    /// deinit_subjects() leaves alone. PrinterState::clear_printer_data() runs it.
    void clear_data() {
        printer_type_.clear();
        pre_print_option_set_ = PrePrintOptionSet();
        z_offset_calibration_strategy_ = ZOffsetCalibrationStrategy::PROBE_CALIBRATE;
        z_offset_save_strategy_ = ZOffsetCalibrationStrategy::PROBE_CALIBRATE;
        external_persistence_ = false;
        // The tune hint subject is seeded from this cached value on re-init.
        z_offset_tune_hint_value_ = ZOffsetTuneHint::SAVE_ON_CONTROLS;
        z_offset_save_enabled_ = true;
        db_z_offset_persists_ = true;
        db_tool_change_resets_z_offset_ = false;
        db_firmware_drops_z_offset_ = false;
        z_position_endstop_numeric_ = false;
        kinematics_.clear();
        db_enclosed_ = false;
        db_hides_dot_dirs_ = false;
        db_timelapse_option_id_.clear();
        heat_soak_macro_.clear();
        firmware_option_defaults_.clear();
    }

    /**
     * @brief Resolve @p type against the printer database
     *
     * @param has_probe decides the strategy when the database names none
     * @return false when the type and strategy are what they already were
     */
    bool set_printer_type(const std::string& type, bool has_probe, bool exclude_object_known);

    /**
     * @brief Synthesize runtime-dependent options into the cached option set
     *
     * Some options are driven by runtime capability discovery rather than the
     * database (the timelapse toggle appears only when the moonraker-timelapse
     * plugin is installed), and the bed_mesh option goes adaptive only when the
     * firmware has [exclude_object]. Idempotent: re-running clears previously
     * synthesized options before re-adding the ones that apply now.
     *
     * @param skip_ops Leveling steps whose skip toggle is offered now
     *        (skip_wrappers::offerable()); a database option for the same
     *        step wins over the toggle.
     */
    void apply_dynamic_options(bool exclude_object_known, bool plugin_records_timelapse,
                               bool timelapse_default,
                               const std::vector<skip_wrappers::Op>& skip_ops = {});

    /**
     * @brief Record whether an installed module persists the z-offset itself
     *
     * While set the strategy resolves to FIRMWARE_MANAGED whatever the type
     * says, and the tune hint to AUTO_SAVED (prestonbrown/helixscreen#1401).
     * The caller re-resolves the type.
     * @return true when the flag changed
     */
    bool set_external_persistence(bool persisted);

    /**
     * @brief Record how Z finds Z0, for the strategy when the database names none
     *
     * @param z_position_endstop_numeric stepper_z position_endstop is a number
     * @param kinematics `[printer] kinematics`
     * The caller re-resolves the type.
     * @return true when either input changed
     */
    bool set_z_homing(bool z_position_endstop_numeric, const std::string& kinematics);
    bool external_persistence() const {
        return external_persistence_;
    }

    /**
     * @brief Record whether the firmware keeps a Z offset per head
     *
     * Feeds the tune hint, which then says the adjustment is saved for the
     * mounted head only. The caller re-resolves the type.
     * @return true when the flag changed
     */
    bool set_z_offset_per_head(bool per_head);

    /**
     * @brief Whether the firmware applies each head's own Z offset at pickup
     *
     * True where discovery found per-head storage (set_z_offset_per_head()) or the
     * database says a tool change re-applies the head's stored offset
     * (`tool_change_resets_z_offset`). An absolute SET_GCODE_OFFSET Z= there lands
     * on the mounted head's offset, so adjustments go relative, and the manual
     * Z-offset calibration is not offered where it ends in one
     * (z_offset_cal_refused()). Published as
     * `z_offset_reapplied_per_head`.
     */
    bool z_offset_reapplied_per_head() const {
        return z_offset_per_head_ || db_tool_change_resets_z_offset_;
    }

    /**
     * @brief Whether the manual Z-offset calibration is refused
     *
     * Only the firmware_managed strategy ends in an absolute SET_GCODE_OFFSET,
     * which would land on the mounted head where each pickup re-applies the
     * head's own offset, and be gone at the next print where the database says
     * the firmware drops it (`z_offset_persists: false`). probe_calibrate and endstop store their
     * result in the probe's z_offset or the endstop position, which a pickup leaves alone (a
     * WonderMaker ZR, whose per-tool offsets are measured against T0's probe;
     * the panel's mounted-tool question covers which head the probe belongs to,
     * tool_offsets::probe_reference_tool()).
     * Published as `z_offset_cal_refused`.
     */
    bool z_offset_cal_refused() const {
        return (z_offset_reapplied_per_head() || db_firmware_drops_z_offset_) &&
               z_offset_calibration_strategy_ == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED;
    }

    /// The soak macro the synthesized heat soak option runs ahead of the
    /// start; empty when the printer has none or the user turned it off.
    void set_heat_soak_macro(std::string macro) {
        heat_soak_macro_ = std::move(macro);
    }

    /// Merge the settings a self-storing firmware holds, keyed by option id.
    /// Merges rather than replaces: Moonraker sends deltas, so a frame mentioning
    /// one setting is silent about the rest. @return true when any changed
    bool merge_firmware_option_defaults(const std::map<std::string, bool>& defaults);

    /// Forget the stored settings, when the connected machine changes. Options
    /// they overrode get their database defaults back;
    /// the caller re-runs apply_dynamic_options(). @return true when any were held
    bool clear_firmware_option_defaults();

    /// The setting a self-storing firmware last reported for option @p id;
    /// empty before its first report.
    [[nodiscard]] std::optional<bool> firmware_option_value(const std::string& id) const;

    /// The database's option for a timelapse the firmware records itself;
    /// empty when the printer has none.
    [[nodiscard]] const std::string& db_timelapse_option_id() const {
        return db_timelapse_option_id_;
    }

    const std::string& printer_type() const {
        return printer_type_;
    }
    const PrePrintOptionSet& pre_print_option_set() const {
        return pre_print_option_set_;
    }
    ZOffsetCalibrationStrategy z_offset_calibration_strategy() const {
        return z_offset_calibration_strategy_;
    }
    /// Where a Save writes the machine-wide offset (resolve_z_offset_save_strategy()).
    /// FIRMWARE_MANAGED means the firmware persists it and there is nothing to save.
    ZOffsetCalibrationStrategy z_offset_save_strategy() const {
        return z_offset_save_strategy_;
    }
    /// The printer database says this printer type is enclosed.
    bool db_enclosed() const {
        return db_enclosed_;
    }

    /// Whether this printer's Klipper skips dot-directories when it resolves a
    /// print (the printer database's `klipper_hides_dot_dirs`): files the app
    /// stages for printing must sit in a visible directory.
    bool klipper_hides_dot_dirs() const {
        return db_hides_dot_dirs_;
    }

    /// Whether this printer's firmware turns the heaters off itself when a
    /// print errors (the printer database's `firmware_owns_error_heaters`):
    /// the app sends no heater command of its own.
    bool firmware_owns_error_heaters() const {
        return db_firmware_owns_error_heaters_;
    }

    /**
     * @brief String subject updated on every change to the resolved type
     *
     * Resets to "" on deinit_subjects()/re-init, and the no-change early return
     * means a soft restart repopulates it only on the next real type change.
     * Treat it as a change signal and read the value from printer_type().
     */
    lv_subject_t* get_printer_type_subject() {
        return &printer_type_subject_;
    }
    /// 1 when HelixScreen offers Save Z Offset, 0 when the strategy has no Save step.
    lv_subject_t* get_z_offset_can_save_subject() {
        return &z_offset_can_save_;
    }
    /// Whether Z-offset saving is offered on this printer, as
    /// helix::zoffset::save_enabled() decides it; feeds the tune hint.
    /// Returns true when the published hint changed.
    bool set_z_offset_save_enabled(bool enabled);

    /// The ZOffsetTuneHint for the resolved type, as an int.
    lv_subject_t* get_z_offset_tune_hint_subject() {
        return &z_offset_tune_hint_;
    }
    /// 1 when z_offset_reapplied_per_head(), as an int for XML.
    lv_subject_t* get_z_offset_reapplied_per_head_subject() {
        return &z_offset_reapplied_per_head_;
    }
    /// 1 when z_offset_cal_refused(), as an int for XML.
    lv_subject_t* get_z_offset_cal_refused_subject() {
        return &z_offset_cal_refused_;
    }

  private:
    friend class PrinterProfileStateTestAccess;

    SubjectManager subjects_;
    bool subjects_initialized_ = false;

    std::string printer_type_;
    PrePrintOptionSet pre_print_option_set_;
    ZOffsetCalibrationStrategy z_offset_calibration_strategy_ =
        ZOffsetCalibrationStrategy::PROBE_CALIBRATE;
    ZOffsetCalibrationStrategy z_offset_save_strategy_ =
        ZOffsetCalibrationStrategy::PROBE_CALIBRATE;
    bool external_persistence_ = false;
    bool z_position_endstop_numeric_ = false;
    std::string kinematics_;
    bool z_offset_per_head_ = false;

    void publish_z_offset_reapplied_per_head();
    ZOffsetTuneHint z_offset_tune_hint_value_ = ZOffsetTuneHint::SAVE_ON_CONTROLS;
    bool z_offset_save_enabled_ = true;
    bool db_z_offset_persists_ = true;
    bool db_tool_change_resets_z_offset_ = false;
    /// The database names the firmware as managing the offset and dropping it.
    bool db_firmware_drops_z_offset_ = false;
    bool db_enclosed_ = false;
    bool db_hides_dot_dirs_ = false;
    bool db_firmware_owns_error_heaters_ = false;
    std::string db_timelapse_option_id_;
    std::string heat_soak_macro_;
    /// What the firmware reports for each pre-print option it stores itself.
    /// Empty on printers whose firmware stores none.
    std::map<std::string, bool> firmware_option_defaults_;

    helix::Subject printer_type_subject_{};
    char printer_type_subject_buf_[128];
    helix::Subject z_offset_can_save_{};
    helix::Subject z_offset_tune_hint_{};
    helix::Subject z_offset_reapplied_per_head_{};
    helix::Subject z_offset_cal_refused_{};
};

} // namespace helix

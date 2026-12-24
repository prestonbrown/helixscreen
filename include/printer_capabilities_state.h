// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "capability_overrides.h"
#include "core/subject.h"
#include "moonraker_types.h"
#include "subject_managed_panel.h"

#include <array>
#include <cstdint>
#include <lvgl.h>
#include <optional>
#include <string>
#include <vector>

namespace helix {

class PrinterDiscovery;

/// Every integer capability subject. XML names and defaults live in the table
/// in printer_capabilities_state.cpp, in this order.
enum class Capability : uint8_t {
    HasQgl,                 ///< quad_gantry_level
    HasZTilt,               ///< z_tilt_adjust
    HasBedMesh,             ///< bed_mesh calibration
    HasNozzleClean,         ///< nozzle clean macro
    HasProbe,               ///< probe or bltouch
    HasHeaterBed,           ///< heated bed
    HasLed,                 ///< controllable LED
    HasAccelerometer,       ///< accelerometer for input shaping
    HasSpoolman,            ///< Spoolman reachable
    HasSpeaker,             ///< M300 beeper or a local sound backend
    HasTimelapse,           ///< moonraker-timelapse
    HasJobQueue,            ///< Moonraker job_queue component
    HasUpdateManager,       ///< Moonraker update_manager component
    HasPurgeLine,           ///< purge/priming capability
    HasFirmwareRetraction,  ///< firmware retraction (G10/G11)
    HasIndividualXyzHoming, ///< 0 on deltas: every axis homes together
    SupportsBeltCompare,    ///< corexy/limited_corexy: the two diagonals are the two belt paths
    BedMoves,               ///< 0 = gantry moves on Z, 1 = bed moves on Z
    IsEnclosed,             ///< enclosure, after the user override
    CanBedDry,              ///< drying on the heated bed is offered: heated bed, enclosed, enough Z
    HasChamberSensor,       ///< chamber temperature sensor
    HasChamberHeater,       ///< active chamber heater
    HasChamberHeaterDiagnostics, ///< chamber heater exposes backend diagnostics
    HasChamberFilterFan,         ///< chamber filter fan (output_pin)
    HasChamberTargetRoute,       ///< chamber target settable around the gcode queue
    HasChamberElementTemp,       ///< backend reports the heating element's temperature
    HasChamberDryer,             ///< backend runs a filament-drying cycle
    HasChamberAirRecirculate,    ///< firmware offers the recirculate chamber air mode
    HasChamberAirExhaust,        ///< firmware offers the exhaust chamber air mode
    HasChamberAirOff,            ///< firmware offers the chamber air off mode
    HasChamber,                  ///< chamber sensor OR heater
    HasScrewsTilt,               ///< screws_tilt_adjust
    HasExcludeObject,            ///< [exclude_object]
    HasLayerPause,               ///< macros that pause a running print at a layer
    HasToolOffsetCal,            ///< automatic tool offset calibration
    HideManualZCalibration,      ///< tool offset calibration also sets the reference tool's Z
    HasPaCal,                    ///< firmware measures pressure advance
    CanAddPaCal,                 ///< a plugin feature can add pressure advance measuring
    HasStepperResonanceCal,      ///< firmware calibrates stepper resonance (vertical artifacts)
    SupportsRippleCheck,         ///< accelerometer + kinematics for the motor ripple speed sweep
    HasWebcam,                   ///< an enabled webcam is configured
    WebcamCount,                 ///< named webcams (what a picker can offer)
    WebcamListGeneration,        ///< bumped by every webcam list, a camera going down included
    HasExtraFans,                ///< controllable fans beyond part cooling
    PowerDeviceCount,            ///< power devices (0 = none)
    SensorCount,                 ///< Moonraker sensors (0 = none)
    HasShakeTune,                ///< Klippain Shake&Tune macros
    HasHeatSoak,                 ///< heat soak macro, after the user override
    HasFanFeedback,              ///< fan tachometer feedback (fan_feedback)
    HasLedEffects,               ///< [led_effect] sections
    HasLedObject,                ///< Klipper reports a light object, whatever the override
    EnclosureTopFitted,          ///< 1 = firmware reports a removable enclosure top fitted;
                                 ///< 0 = removed, not reported yet, or no such report
    MotorCompensationOn,         ///< 1 = the firmware's saved motor compensation switch is on
    MotorCompensationCalibrated, ///< 1 = a completed calibration backs motor compensation
    HardwareGeneration,          ///< bumped whenever discovery or kinematics changes
    HardwareDiscovered,          ///< 1 = a discovery pass of this printer has completed, so a 0
                                 ///< in any capability is its answer and not a missing one
    Count
};

inline constexpr size_t kCapabilityCount = static_cast<size_t>(Capability::Count);

/**
 * @brief Manages printer capability subjects for UI feature visibility
 *
 * Tracks hardware capabilities (probe, heater bed, LED, accelerometer, etc.)
 * and feature availability (spoolman, timelapse, firmware retraction, etc.),
 * one subject per Capability, for reactive UI updates.
 *
 * @note Capability values are set from hardware discovery on connect, with
 *       user overrides applied from CapabilityOverrides. Some capabilities
 *       (spoolman, purge_line, bed_moves) are updated asynchronously.
 */
class PrinterCapabilitiesState {
  public:
    PrinterCapabilitiesState() = default;
    ~PrinterCapabilitiesState() = default;

    PrinterCapabilitiesState(const PrinterCapabilitiesState&) = delete;
    PrinterCapabilitiesState& operator=(const PrinterCapabilitiesState&) = delete;

    /**
     * @brief Initialize capability subjects
     * @param register_xml If true, register subjects with LVGL XML system
     */
    void init_subjects(bool register_xml = true);

    /**
     * @brief Deinitialize subjects (called by SubjectManager automatically)
     */
    void deinit_subjects();

    /// Forget the printer this state described: the plain members that
    /// deinit_subjects() leaves alone, and with the subjects up, the answer
    /// each of them gave. PrinterState::clear_printer_data() runs it.
    void clear_data();

    // Hardware update methods

    /**
     * @brief Update capabilities from hardware discovery with overrides applied
     *
     * Called from PrinterState::set_hardware() when hardware is detected.
     * Uses effective values from capability_overrides (auto-detect + user overrides).
     *
     * @param hardware Auto-detected hardware capabilities
     * @param overrides Capability override layer with effective values
     */
    void set_hardware(const PrinterDiscovery& hardware, const CapabilityOverrides& overrides);

    /**
     * @brief Publish printer_has_led (after the led override) and printer_has_led_object
     *
     * Part of set_hardware(); also called alone when the led override changes.
     */
    void set_led(const PrinterDiscovery& hardware, const CapabilityOverrides& overrides);

    /**
     * @brief Set spoolman availability (async update from Moonraker query)
     *
     * Thread-safe: Uses helix::ui::queue_update() for main-thread execution.
     *
     * @param available True if spoolman is available
     */
    void set_spoolman_available(bool available);

    /**
     * @brief Set purge line capability (from printer type database)
     *
     * Called when printer type is set to update has_purge_line based on
     * printer-specific capabilities.
     *
     * @param has_purge_line True if printer has purge/priming capability
     */
    void set_purge_line(bool has_purge_line);

    /**
     * @brief Set whether the manual Z calibration (paper test) is hidden
     * (from printer type database)
     *
     * Called when printer type is set. True only where the database says the
     * CALIBRATE_TOOL_OFFSETS routine sets every tool's Z, the reference tool
     * included, so the paper test has nothing left to set.
     *
     * @param hide True if the paper test is redundant on this printer
     */
    void set_hide_manual_z_calibration(bool hide);

    /**
     * @brief Publish the printer's webcam list (async update from discovery)
     *
     * Keeps every entry so a camera view configured with a `source` name can
     * find its camera (webcam::select_webcam), and derives the auto-pick
     * (webcam::auto_pick) into the single-feed getters below, which every
     * caller with no preference reads. `printer_has_webcam` follows the
     * auto-pick; `webcam_count` is the number of NAMED entries — the ones a
     * picker can offer.
     *
     * Thread-safe: Uses helix::ui::queue_update() for main-thread execution.
     */
    void set_webcams(std::vector<WebcamInfo> cams);

    /**
     * @brief Publish a single feed by URL, or no feed at all
     *
     * The one-entry form of set_webcams() for callers that have URLs rather
     * than a Moonraker list (the mock client, tests). A non-empty stream_url
     * is taken to be MJPEG — the caller vouches for it — so the auto-pick
     * streams it instead of polling the snapshot.
     *
     * Thread-safe: Uses helix::ui::queue_update() for main-thread execution.
     *
     * @param available False publishes an empty list
     */
    void set_webcam_available(bool available, const std::string& stream_url = "",
                              const std::string& snapshot_url = "", bool flip_h = false,
                              bool flip_v = false, int target_fps = 15);

    /**
     * @brief Set timelapse plugin availability (async update)
     *
     * Thread-safe: Uses helix::ui::queue_update() for main-thread execution.
     *
     * @param available True if moonraker-timelapse plugin is installed and responding
     */
    void set_timelapse_available(bool available);

    /**
     * @brief Set job queue availability (async update from Moonraker's
     * server.info components list)
     *
     * Thread-safe: Uses helix::ui::queue_update() for main-thread execution.
     *
     * @param available True if Moonraker lists the job_queue component
     */
    void set_job_queue_available(bool available);

    /**
     * @brief Set update_manager availability (Moonraker's server.info components list)
     *
     * Thread-safe: defers to the main thread.
     */
    void set_update_manager_available(bool available);

    /**
     * @brief Set has individual XYZ homing (from kinematics detection)
     *
     * @param has_individual_xyz_homing True if XYZ axes can be homed individually,
     * false otherwise (delta/rotary_delta)
     */
    void set_has_individual_xyz_homing(bool has_individual_xyz_homing);

    /// 1 when the kinematics is a CoreXY whose two diagonals are the two belt
    /// paths (corexy, limited_corexy) - what Belt Tension measures. Set from
    /// PrinterState::set_kinematics.
    void set_supports_belt_compare(bool supports);

    /**
     * @brief Set bed moves on Z axis (from kinematics detection)
     *
     * @param bed_moves True if bed moves on Z (corexy), false if gantry moves (cartesian/delta)
     */
    void set_bed_moves(bool bed_moves);

    /// Enclosed printer, and whether drying on the heated bed is offered
    /// (prestonbrown/helixscreen#1730). Resolved by PrinterState.
    void set_bed_drying(bool enclosed, bool can_bed_dry);

    /// Whether the firmware reports a removable enclosure top fitted, from a
    /// status frame (include/enclosure_top.h). set_hardware() clears it.
    /// Main thread only.
    void set_enclosure_top_fitted(bool fitted);

    /// The last enclosure-top report; false before any.
    [[nodiscard]] bool enclosure_top_fitted() const {
        return capability_value(Capability::EnclosureTopFitted) != 0;
    }

    /// The firmware's motor compensation report, from a status frame
    /// (include/stepper_resonance_calibration.h). A field the frame leaves out
    /// keeps its last value; set_hardware() clears both. Main thread only.
    void set_motor_compensation(std::optional<bool> saved_on, std::optional<bool> calibrated);

    /// The last motor compensation report; false before any.
    [[nodiscard]] bool motor_compensation_on() const {
        return capability_value(Capability::MotorCompensationOn) != 0;
    }
    [[nodiscard]] bool motor_compensation_calibrated() const {
        return capability_value(Capability::MotorCompensationCalibrated) != 0;
    }

    /** @brief Override chamber sensor capability after manual assignment resolution */
    void set_has_chamber_sensor(bool available);

    /** @brief Override chamber heater capability after manual assignment resolution */
    void set_has_chamber_heater(bool available);

    /// Whether the printer has a chamber heater, detected or manually assigned.
    [[nodiscard]] bool has_chamber_heater() const {
        return capability_value(Capability::HasChamberHeater) != 0;
    }

    /** @brief Set chamber-heater diagnostics capability (backend diagnostics object resolved) */
    void set_has_chamber_heater_diagnostics(bool available);

    /** @brief Set chamber filter-fan capability (backend filter pin resolved) */
    void set_has_chamber_filter_fan(bool available);

    /** @brief Set chamber target-route capability (backend names a set-target method) */
    void set_has_chamber_target_route(bool available);

    /** @brief Set chamber element-temperature capability (backend reports one) */
    void set_has_chamber_element_temp(bool available);

    /** @brief Set chamber filament-dryer capability (backend has a drying cycle) */
    void set_has_chamber_dryer(bool available);

    /**
     * @brief Set stepper_z position_endstop value (for non-probe printers)
     *
     * Stores the configured position_endstop from stepper_z in Klipper's
     * configfile.settings. Used as the "saved z-offset" reference for
     * endstop-based printers during Z-offset calibration.
     *
     * @param microns position_endstop in microns (e.g., 235000 for 235.0mm)
     */
    void set_stepper_z_endstop_microns(int microns) {
        stepper_z_endstop_microns_ = microns;
    }

    /**
     * @brief Get stepper_z position_endstop value in microns
     *
     * @return position_endstop in microns, or 0 if not set
     */
    int get_stepper_z_endstop_microns() const {
        return stepper_z_endstop_microns_;
    }

    /**
     * @brief Set power device count (async update from Moonraker query)
     *
     * Thread-safe: Uses helix::ui::queue_update() for main-thread execution.
     *
     * @param count Number of discovered power devices
     */
    void set_power_device_count(int count);

    /**
     * @brief Set Moonraker sensor count (async update from discovery)
     *
     * Thread-safe: Uses helix::ui::queue_update() for main-thread execution.
     *
     * @param count Number of discovered Moonraker sensors
     */
    void set_sensor_count(int count);

    // Subject accessors

    /// Announce that discovered hardware changed (a new discovery, new kinematics).
    void bump_hardware_generation();

    /// Say whether this printer's discovery has completed (Capability::HardwareDiscovered).
    /// Main thread only. It stays set across a reconnect or a Klipper restart, since the
    /// capability subjects keep the last pass's answers too.
    void set_hardware_discovered(bool discovered);

    /// Death signal for every capability subject; pass it to observe<V>().
    [[nodiscard]] SubjectLifetime get_subjects_lifetime() const {
        return subjects_.get_subjects_lifetime();
    }

    /// The subject for one capability. Valid once init_subjects() has run.
    lv_subject_t* subject(Capability cap) const {
        return const_cast<lv_subject_t*>(&capability_subjects_[static_cast<size_t>(cap)]);
    }

    /// What the Tool Offsets entry does on this printer, translated
    /// (`printer_tool_offset_cal_description`). Valid once init_subjects() has run.
    lv_subject_t* tool_offset_cal_description_subject() {
        return &tool_offset_cal_description_;
    }

    /// Re-render the translated strings this state holds in the new language.
    /// Main thread.
    void on_language_changed();

    /**
     * @brief Set speaker availability from local sound backend detection.
     *
     * Called after SoundManager initializes to ensure sound settings are visible
     * even before hardware discovery completes (or when Klipper is not connected).
     * set_hardware() may later update this based on full capability evaluation.
     */
    void set_sound_backend_available(bool available);

    /// Every enabled webcam discovery found, in Moonraker's order. Main thread only.
    const std::vector<WebcamInfo>& get_webcams() const {
        return webcams_;
    }

    /// MJPEG stream URL of the auto-picked webcam (empty if none)
    const std::string& get_webcam_stream_url() const {
        return webcam_stream_url_;
    }

    /// Snapshot URL of the auto-picked webcam (empty if none)
    const std::string& get_webcam_snapshot_url() const {
        return webcam_snapshot_url_;
    }

    /// Webcam flip flags from Moonraker config
    bool get_webcam_flip_horizontal() const {
        return webcam_flip_h_;
    }
    bool get_webcam_flip_vertical() const {
        return webcam_flip_v_;
    }

    /// Configured target FPS from Moonraker webcam config (default 15)
    int get_webcam_target_fps() const {
        return webcam_target_fps_;
    }

    // Convenience methods

    /**
     * @brief Check if printer has a probe
     * @return true if [probe] or [bltouch] section exists in Klipper config
     */
    bool has_probe() const {
        return capability_value(Capability::HasProbe) != 0;
    }

  private:
    /// Update combined printer_has_chamber_ from sensor and heater flags
    void update_has_chamber();

    SubjectManager subjects_;
    bool subjects_initialized_ = false;

    /// Capability answers that arrived before the subjects existed.
    ///
    /// Discovery runs on the WebSocket thread and its answers reach here through
    /// AsyncLifetimeGuard::defer(), so on a fast printer they can land before
    /// init_subjects() has run. Writing a subject before its first init is already
    /// wrong, and INIT_SUBJECT_INT would then reset it to the hardcoded default
    /// anyway - the answer is simply lost, and nothing re-runs discovery in a
    /// stable session. A lost HasSpoolman keeps a connected Spoolman dark for
    /// the whole session: SpoolmanManager's observer watches that flag's falling
    /// edge and drops the identity cache behind every slot's vendor and
    /// material. Latch instead, and seed init_subjects() from what we already know.
    std::array<std::optional<int>, kCapabilityCount> pending_capability_values_{};

    /// Write a capability subject, or latch the value when subjects do not exist.
    void set_capability(Capability cap, int value);

    /// The subject's value, or before init the latched (else default) value.
    int capability_value(Capability cap) const;

    /// Replay everything latched before init_subjects() ran.
    void apply_pending_capability_values();

    /// Generation guard for the async setters that defer their subject writes to
    /// the main thread. Invalidated by `deinit_subjects()` and by destruction, so
    /// a callback still queued when the subjects go away is dropped instead of
    /// notifying a freed observer list (#1165, #1146). Declared after
    /// `subjects_` so it is destroyed first, ahead of the SubjectManager that
    /// deinits what those callbacks write.
    AsyncLifetimeGuard async_lifetime_;

    /// stepper_z position_endstop from configfile.settings (microns)
    int stepper_z_endstop_microns_ = 0;

    std::array<helix::Subject, kCapabilityCount> capability_subjects_{};
    helix::Subject tool_offset_cal_description_{};
    char tool_offset_cal_description_buf_[160] = {};
    /// The untranslated description set_hardware() chose; rendered through
    /// lv_tr() at init, on set_hardware() and on a language change.
    const char* tool_offset_cal_description_key_ = "";

    /// Write the description in the current language, once the subject exists.
    void render_tool_offset_cal_description();
    std::vector<WebcamInfo> webcams_; // every enabled webcam, Moonraker order
    std::string webcam_stream_url_;   // auto-pick: MJPEG stream URL
    std::string webcam_snapshot_url_; // snapshot URL
    bool webcam_flip_h_ = false;      // flip horizontal
    bool webcam_flip_v_ = false;      // flip vertical
    int webcam_target_fps_ = 15;      // configured target FPS
};

} // namespace helix

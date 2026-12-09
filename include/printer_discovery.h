// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file printer_discovery.h
 * @brief Single source of truth for all discovered printer hardware
 *
 * Holds:
 * - Hardware lists (heaters, fans, sensors, leds, steppers)
 * - Capability flags (has_qgl, has_probe, etc.)
 * - Macros
 * - AMS/MMU detection
 */

#include "ams_type.h"
#include "build_volume.h"
#include "calibration_config_results.h"
#include "core/text_io.h" // helix::text_io::to_upper
#include "fan_heaters.h"
#include "fan_tachometers.h"
#include "filament_database.h" // filament::kDefaultDiameterMm
#include "fit_check.h"
#include "hardware_object_table.h"
#include "json_fwd.h"
#include "leveling_probe_points.h"
#include "motor_ripple_types.h"
#include "pa_tower_plan.h"
#include "preprint_skip_wrappers.h"
#include "signal_macro_names.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace helix {

/// Describes one detected AMS/filament system
struct DetectedAmsSystem {
    AmsType type = AmsType::NONE;
    std::string name; // Human-readable: "Happy Hare", "AFC", "Tool Changer"
};

/// Which screws-tilt module a printer runs. Upstream [screws_tilt_adjust]
/// reports through SCREWS_TILT_CALCULATE console lines; the Snapmaker U1 ships
/// its own [auto_screws_tilt_adjust] whose results arrive as a status object.
enum class ScrewsTiltDialect {
    Standard,      ///< upstream [screws_tilt_adjust]
    SnapmakerAuto, ///< Snapmaker U1 [auto_screws_tilt_adjust]
};

class PrinterDiscovery {
  public:
    // Defined in the .cpp: the class is large, and inline copies of these in
    // every caller cost firmware flash.
    PrinterDiscovery();
    PrinterDiscovery(const PrinterDiscovery&);
    PrinterDiscovery(PrinterDiscovery&&) noexcept;
    PrinterDiscovery& operator=(const PrinterDiscovery&);
    PrinterDiscovery& operator=(PrinterDiscovery&&) noexcept;
    ~PrinterDiscovery();

    /**
     * @brief Parse Klipper objects from printer.objects.list response
     *
     * Extracts all hardware components and capabilities from the object list.
     * This is the single entry point for hardware discovery.
     *
     * @param objects JSON array of object names from printer.objects.list
     */
    void parse_objects(const nlohmann::json& objects);

    /**
     * @brief Status fields that decide a claim the object list cannot
     *
     * Empty unless a filament system is present by name only and has to show
     * a supported API before it may claim the printer. The discovery sequence
     * queries these (a `printer.objects.query` "objects" map) before the
     * hardware callback and hands the reply to settle_status_claims().
     */
    [[nodiscard]] nlohmann::json claim_status_query() const;

    /**
     * @brief Finish the claims claim_status_query() left open
     *
     * @param status The `status` object of the query's reply; empty when the
     *               query failed, which settles every open claim as unclaimed.
     */
    void settle_status_claims(const nlohmann::json& status);

  private:
    /// Fill detected_ams_systems_ from the flags the scan (and any settled
    /// status claim) left behind.
    void register_detected_ams_systems();

  public:
    /**
     * @brief Parse configfile keys to detect accelerometers
     *
     * Klipper's objects/list only returns objects with get_status() methods.
     * Accelerometer modules (adxl345, lis2dw, mpu9250, resonance_tester) don't
     * have get_status() since they're on-demand calibration tools.
     * Must check configfile instead.
     *
     * @param config JSON object from configfile.config response
     */
    void parse_config_keys(const nlohmann::json& config);

    /**
     * @brief Derive the build volume from the configfile [stepper_*] sections
     *
     * The X/Y travel limits and the Z height are the most discriminating
     * evidence PrinterDetector has: most database entries carry a
     * build_volume_range heuristic. configfile.settings reports the resolved
     * value for every stepper key, so this is available as soon as the
     * configfile query returns — long before the safety-limits fetch that is
     * the other writer of this field.
     *
     * Every field is presence-checked: Klipper emits nulls for keys a printer
     * does not define, and a bare .get<float>() on one throws type_error.302.
     *
     * @param settings JSON object from a configfile.settings response
     * @return true when a usable X or Y extent was found and stored
     */
    bool parse_build_volume(const nlohmann::json& settings);

    /**
     * @brief Reset all discovered hardware to initial state
     *
     * @note This clears ALL fields including printer info (hostname, versions, etc),
     *       except server_takes_print_start_tools(), which discovery reads from
     *       server.info before the object list. When using parse_objects(), call
     *       the other printer info setters AFTER parse_objects(), since it calls
     *       clear() internally.
     */
    void clear();

    // ========================================================================
    // Hardware Lists
    // ========================================================================

    [[nodiscard]] const std::vector<std::string>& heaters() const {
        return heaters_;
    }

    [[nodiscard]] const std::vector<std::string>& fans() const {
        return fans_;
    }

    [[nodiscard]] const std::vector<std::string>& load_cells() const {
        return load_cells_;
    }

    [[nodiscard]] const std::vector<std::string>& sensors() const {
        return sensors_;
    }

    [[nodiscard]] const std::vector<std::string>& leds() const {
        return leds_;
    }

    [[nodiscard]] const std::vector<std::string>& steppers() const {
        return steppers_;
    }

    // ========================================================================
    // Classified objects and config sections
    // ========================================================================

    /// Objects from printer.objects.list whose class is one of @p kinds, in discovery order.
    [[nodiscard]] std::vector<std::string>
    objects_of(const std::vector<hw::ObjectKind>& kinds) const;

    /// Every named object with its kind, in discovery order (Unknown kinds included).
    [[nodiscard]] std::vector<std::pair<std::string, hw::ObjectKind>> object_kinds() const;

    /// Config sections (configfile.config keys) whose class is one of @p kinds, in config order.
    [[nodiscard]] std::vector<std::string>
    sections_of(const std::vector<hw::ObjectKind>& kinds) const;

    /// Body of a classified config section recorded by parse_config_keys(), or nullptr.
    [[nodiscard]] const nlohmann::json* section(std::string_view name) const;

    /// Every MCU object ("mcu", "mcu toolhead", ...) in discovery order.
    [[nodiscard]] std::vector<std::string> mcus() const {
        return objects_of({hw::ObjectKind::Mcu});
    }

    // ========================================================================
    // Capability Flags
    // ========================================================================

    [[nodiscard]] bool has_qgl() const {
        return has_qgl_;
    }

    [[nodiscard]] bool has_z_tilt() const {
        return has_z_tilt_;
    }

    [[nodiscard]] bool has_bed_mesh() const {
        return has_bed_mesh_;
    }

    [[nodiscard]] bool has_probe() const {
        return has_probe_;
    }

    [[nodiscard]] bool has_heater_bed() const {
        return has_heater_bed_;
    }

    [[nodiscard]] bool has_mmu() const {
        return has_mmu_;
    }

    [[nodiscard]] bool has_snapmaker() const {
        return has_snapmaker_;
    }

    [[nodiscard]] bool has_tool_changer() const {
        return has_tool_changer_;
    }

    /// Whether the firmware ships AUTO_FEEDING_BATCH, the macro that wraps a
    /// multi-head feed with target snapshot/restore and next-head preheat.
    /// Absent on firmware before 1.6; the batch path falls back to bare
    /// AUTO_FEEDING per head when this is false.
    [[nodiscard]] bool has_auto_feeding_batch() const {
        return has_auto_feeding_batch_;
    }

    /// Whether a pin_watch dock-sensor extra is configured.
    [[nodiscard]] bool has_pin_watch() const {
        return has_pin_watch_;
    }

    /// An `AFC_unit` object is present, which only PAXX's AFC-Lite stub
    /// publishes. A plain fact about the object list; what it means for backend
    /// selection is decided alongside has_snapmaker().
    [[nodiscard]] bool has_afc_lite() const {
        return has_afc_lite_;
    }

    /// The `zmod_afclite` object is present: Z-Mod's AFC shim for the Creator 5
    /// line, which publishes the `AFC` / `AFC_lane` / `AFC_unit` objects an AFC
    /// panel wants. A plain fact about the object list; what it means for
    /// backend selection is decided alongside the changer fingerprint
    /// (toolchanger_addon::zmod_c5_present).
    [[nodiscard]] bool has_zmod_afclite() const {
        return has_zmod_afclite_;
    }

    /// Z-Mod's built-in AFC emulation: the `AFC` object beside Z-Mod's own
    /// `zmod_color` and without the afclite shim's own object, with lanes
    /// `lane1..N` where lane N is physical slot N (the AD5X's IFS port, the
    /// Creator 5's head). Z-Mod's lane picker publishing AFC-shaped objects,
    /// not the AFC project: the emulation registers no `AFC_extruder` and no
    /// `AFC_hub`, which the AFC add-on (`zmod_afc_full`) always does. A plain
    /// fact about the object list; backend selection decides what it means.
    [[nodiscard]] bool has_zmod_afc() const {
        return has_afc_object_ && has_zmod_color_ && !has_zmod_afclite_ &&
               afc_extruder_names_.empty() && afc_hub_names_.empty();
    }

    /// The [medusahc] object exists. A plain fact about the object list; what
    /// it means is helix::toolchanger_addon's business.
    [[nodiscard]] bool has_medusahc() const {
        return has_medusahc_;
    }

    /// The object's name as reported, for subscribing to it.
    [[nodiscard]] const std::string& medusahc_object_name() const {
        return medusahc_object_name_;
    }

    /// The INDX toolboard module is configured: an `indx` object, or an
    /// `[indx]` configfile section. What it means is helix::indx's business.
    [[nodiscard]] bool has_indx() const {
        return has_indx_;
    }

    /// A Lane Status Surface producer publishes a `lane_status` object
    /// (lane-status-spec). Claims the printer only when no backend of
    /// its own does (register_detected_ams_systems()).
    [[nodiscard]] bool has_lane_status() const {
        return has_lane_status_;
    }

    /// The `save_variables` object exists.
    [[nodiscard]] bool has_save_variables() const {
        return has_save_variables_;
    }

    /// The `mod_params` object exists: Forge-X's klippy plugin, which registers
    /// SET_MOD and its siblings as plain commands, never as gcode macros.
    [[nodiscard]] bool has_mod_params() const {
        return has_mod_params_;
    }

    /// A `spoollink` object, or a `[spoollink]` configfile section. What it
    /// means is helix::printer_switches_active_spool()'s business.
    [[nodiscard]] bool has_spoollink() const {
        return has_spoollink_;
    }

    /// A `[pa_adjust]` configfile section. It has no status object, so this is
    /// the only evidence of it. What it means is helix::pacal's business.
    [[nodiscard]] bool has_pa_adjust() const {
        return has_pa_adjust_;
    }

    /// Full Klipper object name of the pin_watch section (e.g. "pin_watch io"),
    /// for subscribing to it. Empty when there is none.
    [[nodiscard]] const std::string& pin_watch_object_name() const {
        return pin_watch_object_name_;
    }

    [[nodiscard]] bool has_chamber_heater() const {
        return has_chamber_heater_;
    }

    [[nodiscard]] bool has_chamber_sensor() const {
        return has_chamber_sensor_;
    }

    [[nodiscard]] const std::string& chamber_sensor_name() const {
        return chamber_sensor_name_;
    }

    [[nodiscard]] const std::string& chamber_heater_name() const {
        return chamber_heater_name_;
    }

    [[nodiscard]] const std::string& chamber_heater_object_name() const {
        return chamber_heater_object_name_;
    }

    /// Matched chamber-heater backend id ("" when no chamber heater).
    [[nodiscard]] const std::string& chamber_heater_backend_id() const {
        return chamber_heater_backend_id_;
    }
    /// Diagnostics status object bound by the backend ("" when none).
    [[nodiscard]] const std::string& chamber_diagnostics_object() const {
        return chamber_diagnostics_object_;
    }
    /// Filter-fan output_pin bound by the backend ("" when none).
    [[nodiscard]] const std::string& chamber_filter_fan_pin() const {
        return chamber_filter_fan_pin_;
    }

    /// Full object name of the chamber cooling temperature_fan (empty if none).
    /// Recorded independent of the heater pick — see chamber_cooling_fan_name_.
    [[nodiscard]] const std::string& chamber_cooling_fan_name() const {
        return chamber_cooling_fan_name_;
    }

    /// Cooling fan's configured resting/off target in decidegrees (×10), or 0 if
    /// unknown. Read from configfile.settings[<fan>].target_temp during discovery.
    /// `M141 S0` resets the cooling fan to this value, so recognizing it lets the
    /// chamber report Off instead of misreading the resting target as Maintaining.
    void set_chamber_fan_resting_deci(int deci) {
        chamber_fan_resting_deci_ = deci;
    }
    [[nodiscard]] int chamber_fan_resting_deci() const {
        return chamber_fan_resting_deci_;
    }

    /// Record a fan's configured `max_power` (from configfile.settings), keyed by
    /// lowercased object name. Klipper reports `speed` scaled by this value, so
    /// PrinterFanState divides it back out to display the logical fraction
    /// (matching Mainsail). See PrinterFanState::normalize_speed().
    void set_fan_max_power(const std::string& object_name, double max_power) {
        fan_max_power_[object_name] = max_power;
    }
    [[nodiscard]] const std::unordered_map<std::string, double>& fan_max_power() const {
        return fan_max_power_;
    }

    /// Which fan each separately published tachometer reading measures, resolved
    /// from configfile.settings (fan_tach::map_from_config).
    void set_fan_tachometers(fan_tach::TachMap map) {
        fan_tachometers_ = std::move(map);
    }
    [[nodiscard]] const fan_tach::TachMap& fan_tachometers() const {
        return fan_tachometers_;
    }

    /// Each [heater_fan] and the heaters that drive it, from configfile.settings.
    void set_heater_fans(fan_heaters::HeaterFanMap map) {
        heater_fans_ = std::move(map);
    }
    [[nodiscard]] const fan_heaters::HeaterFanMap& heater_fans() const {
        return heater_fans_;
    }

    [[nodiscard]] bool has_led() const {
        return has_led_;
    }

    [[nodiscard]] const std::vector<std::string>& led_effects() const {
        return led_effects_;
    }

    [[nodiscard]] bool has_led_effects() const {
        return has_led_effects_;
    }

    [[nodiscard]] const std::vector<std::string>& led_macros() const {
        return led_macros_;
    }

    [[nodiscard]] bool has_led_macros() const {
        return !led_macros_.empty();
    }

    [[nodiscard]] bool has_accelerometer() const {
        return has_accelerometer_;
    }

    [[nodiscard]] bool has_filament_sensors() const {
        return !filament_sensor_names_.empty();
    }

    [[nodiscard]] bool has_firmware_retraction() const {
        return has_firmware_retraction_;
    }

    [[nodiscard]] bool has_timelapse() const {
        return has_timelapse_;
    }

    [[nodiscard]] bool has_exclude_object() const {
        return has_exclude_object_;
    }

    [[nodiscard]] bool has_screws_tilt() const {
        return has_screws_tilt_;
    }

    /// Which screws-tilt module backs the capability. Standard whenever
    /// upstream [screws_tilt_adjust] is configured, alone or alongside
    /// Snapmaker's — SCREWS_TILT_CALCULATE works and is the simpler path.
    /// SnapmakerAuto only when the U1's module is the sole one. Also the
    /// answer for a printer with neither module: the dialect is meaningless
    /// until the capability exists, and must not claim the U1's.
    [[nodiscard]] ScrewsTiltDialect screws_tilt_dialect() const {
        return (has_snapmaker_auto_screws_tilt_ && !has_standard_screws_tilt_)
                   ? ScrewsTiltDialect::SnapmakerAuto
                   : ScrewsTiltDialect::Standard;
    }

    [[nodiscard]] bool has_klippain_shaketune() const {
        return has_klippain_shaketune_;
    }

    [[nodiscard]] bool has_speaker() const {
        return has_speaker_;
    }

    [[nodiscard]] bool has_fan_feedback() const {
        return has_fan_feedback_;
    }

    /**
     * @brief Check if connected printer runs Kalico (Klipper fork with MPC support)
     *
     * Detected from printer.info "app" field returning "Kalico".
     */
    [[nodiscard]] bool is_kalico() const {
        return is_kalico_;
    }

    /**
     * @brief Set Kalico detection flag
     * @param kalico true if printer.info reports app as "Kalico"
     */
    void set_is_kalico(bool kalico) {
        is_kalico_ = kalico;
    }

    /// Whether this firmware's SAVE_CONFIG takes RESTART=0 (Kalico): write the
    /// file and stay up. Mainline Klipper has no such parameter. Whether a
    /// given save may use it depends on what is pending:
    /// save_config::restart_required() (include/save_config_live.h).
    [[nodiscard]] bool save_config_takes_restart_param() const {
        return save_config_takes_restart_param_;
    }

    /// Whether this firmware's PID_CALIBRATE takes TOLERANCE (Kalico): it repeats
    /// heating cycles until the last ones agree that closely. Mainline Klipper
    /// runs a fixed number of cycles and has no such parameter.
    [[nodiscard]] bool pid_calibrate_takes_tolerance() const {
        return pid_calibrate_takes_tolerance_;
    }

    /// The firmware's own name, as people know it: "Kalico" for that fork, else "Klipper".
    [[nodiscard]] const char* firmware_name() const {
        return is_kalico_ ? "Kalico" : "Klipper";
    }

    [[nodiscard]] bool supports_leveling() const {
        return has_qgl() || has_z_tilt() || has_bed_mesh();
    }

    [[nodiscard]] bool supports_chamber() const {
        return has_chamber_heater() || has_chamber_sensor();
    }

    // ========================================================================
    // AMS/MMU Detection
    // ========================================================================

    [[nodiscard]] AmsType mmu_type() const {
        return mmu_type_;
    }

    /// @brief Alias for mmu_type()
    [[nodiscard]] AmsType get_mmu_type() const {
        return mmu_type_;
    }

    /// @brief A filament system of @p type is on this printer: it is the
    /// detected system, or one that discovery found loaded beside it.
    [[nodiscard]] bool has_filament_system(AmsType type) const {
        if (type == AmsType::NONE) {
            return false;
        }
        return mmu_type_ == type ||
               std::find(coexisting_systems_.begin(), coexisting_systems_.end(), type) !=
                   coexisting_systems_.end();
    }

    /// @brief Physical slot count for a detected QIDI Box (0 if none).
    ///
    /// Derived from the number of `box_stepper slot<N>` objects in
    /// printer.objects.list. Values 4/8/12/16 for 1-4 boxes chained.
    /// Returns 0 when mmu_type() != QIDI_BOX.
    [[nodiscard]] int qidi_box_slot_count() const {
        return qidi_box_slot_count_;
    }

    /// @brief Every filament-system object inventory discovery keeps, for code
    /// that must cover all of them without naming each system (the hardware
    /// fingerprint). A new inventory list joins here beside its member.
    [[nodiscard]] std::vector<const std::vector<std::string>*> filament_system_inventories() const {
        return {&afc_lane_names_,   &afc_hub_names_,      &afc_unit_object_names_,
                &afc_buffer_names_, &afc_extruder_names_, &mmu_encoder_names_,
                &mmu_servo_names_,  &ace_object_names_};
    }

    /// @brief Every filament-system presence flag and count, for the same
    /// purpose. A new flag or count joins here beside its member.
    [[nodiscard]] std::vector<int> filament_system_facts() const {
        return {has_snapmaker_, has_afc_lite_,        has_zmod_afclite_,    has_zmod_afc(),
                has_indx_,      has_openams_manager_, qidi_box_slot_count_, has_lane_status_};
    }

    /// @brief All detected AMS/filament systems (may include multiple backends)
    [[nodiscard]] const std::vector<DetectedAmsSystem>& detected_ams_systems() const {
        return detected_ams_systems_;
    }

    [[nodiscard]] const std::vector<std::string>& afc_lane_names() const {
        return afc_lane_names_;
    }

    /// @brief Alias for afc_lane_names()
    [[nodiscard]] const std::vector<std::string>& get_afc_lane_names() const {
        return afc_lane_names_;
    }

    [[nodiscard]] const std::vector<std::string>& afc_hub_names() const {
        return afc_hub_names_;
    }

    /// @brief Alias for afc_hub_names()
    [[nodiscard]] const std::vector<std::string>& get_afc_hub_names() const {
        return afc_hub_names_;
    }

    [[nodiscard]] const std::vector<std::string>& afc_unit_object_names() const {
        return afc_unit_object_names_;
    }

    [[nodiscard]] const std::vector<std::string>& afc_buffer_names() const {
        return afc_buffer_names_;
    }

    [[nodiscard]] const std::vector<std::string>& afc_extruder_names() const {
        return afc_extruder_names_;
    }

    [[nodiscard]] const std::vector<std::string>& tool_names() const {
        return tool_names_;
    }

    /// @brief Extruders the user marked Not a tool (helix::inventory). Kept by
    ///        clear(), so every later parse_objects() honors it. Set before parsing.
    void set_non_tool_extruders(std::vector<std::string> names) {
        non_tool_extruders_ = std::move(names);
    }

    [[nodiscard]] const std::vector<std::string>& non_tool_extruders() const {
        return non_tool_extruders_;
    }

    /// @brief The extruder heaters that are tools: every is_extruder_name()
    ///        heater, in discovery order, minus non_tool_extruders() unless the
    ///        printer reports tool objects of its own. The one list discovery's
    ///        tool count and ToolState's tool build both read.
    [[nodiscard]] std::vector<std::string> tool_extruder_names() const;

    /// @brief Whether a filament system (an MMU, a native multi-slot system, a
    ///        lane-status producer) is detected: it lays out tools and slots itself,
    ///        so the extruder count does not decide them.
    [[nodiscard]] bool filament_system_lays_out_tools() const {
        return filament_system_lays_out_tools_;
    }

    /// @brief Whether the tools came from tool objects (klipper-toolchanger's
    ///        [tool N]) rather than from the extruder count.
    [[nodiscard]] bool tool_objects_reported() const {
        return tool_objects_reported_;
    }

    /**
     * @brief Put the tools in the order klipper-toolchanger numbers them.
     *
     * A tool's position in tool_names() is its slot, and slot i is selected and
     * labelled as tool number i, so the list follows Klipper's numbering rather
     * than the names: `[tool Right]` numbered 0 comes before `[tool Left]`
     * numbered 1. @p toolchanger_status is the toolchanger object's status,
     * whose tool_names are in tool-number order. Tools it does not list (no
     * tool_number) follow in name order. A status with no tool_names leaves the
     * list as discovered.
     *
     * The same status's tool_numbers, paired with its tool_names, become
     * tool_numbers(): Klipper's number for each tool, which can skip (T0 and T2
     * only), so it is not always the tool's position.
     */
    void order_tools_by_number(const nlohmann::json& toolchanger_status);

    /// Record each `[tool <name>]` section's configured `tool_number` from a
    /// configfile.settings object. That is the tool's own number, which an
    /// ASSIGN_TOOL at runtime does not change. Keyed by the lowercased tool
    /// name, as Klipper lowercases settings section names.
    void parse_configured_tool_numbers(const nlohmann::json& settings);
    [[nodiscard]] const std::unordered_map<std::string, int>& configured_tool_numbers() const {
        return configured_tool_numbers_;
    }

    /// @brief klipper-toolchanger's tool number for each entry of tool_names(),
    /// -1 for a tool it does not number. Empty until order_tools_by_number() has
    /// seen tool_numbers, or once tool_names() changes after it.
    [[nodiscard]] std::vector<int> tool_numbers() const {
        return tool_numbers_.size() == tool_names_.size() ? tool_numbers_ : std::vector<int>{};
    }

    /// @brief Alias for tool_names()
    [[nodiscard]] const std::vector<std::string>& get_tool_names() const {
        return tool_names_;
    }

    [[nodiscard]] const std::vector<std::string>& filament_sensor_names() const {
        return filament_sensor_names_;
    }

    /// @brief Alias for filament_sensor_names()
    [[nodiscard]] const std::vector<std::string>& get_filament_sensor_names() const {
        return filament_sensor_names_;
    }

    [[nodiscard]] const std::vector<std::string>& width_sensor_objects() const {
        return width_sensor_objects_;
    }

    [[nodiscard]] bool has_width_sensors() const {
        return !width_sensor_objects_.empty();
    }

    [[nodiscard]] const std::vector<std::string>& mmu_encoder_names() const {
        return mmu_encoder_names_;
    }

    /// @brief Klipper object names of every detected ACE unit.
    ///
    /// One of `filament_hub` (native GoKlipper), `ace` (community drivers), or
    /// one-or-more `ace_instance_N` (the ACEPRO driver, #1107).
    /// The discovery sequence subscribes each of these so the ACE backend gets
    /// live status. Empty when mmu_type() != AmsType::ACE.
    [[nodiscard]] const std::vector<std::string>& ace_object_names() const {
        return ace_object_names_;
    }

    [[nodiscard]] const std::vector<std::string>& mmu_servo_names() const {
        return mmu_servo_names_;
    }

    // ========================================================================
    // Macro Detection
    // ========================================================================

    [[nodiscard]] const std::unordered_set<std::string>& macros() const {
        return macros_;
    }

    /// @brief Alias for macros()
    [[nodiscard]] const std::unordered_set<std::string>& get_macros() const {
        return macros_;
    }

    /**
     * @brief Check if a macro exists (case-insensitive)
     * @param name Macro name to check
     * @return true if the macro exists
     */
    [[nodiscard]] bool has_macro(const std::string& name) const {
        return macros_.count(helix::text_io::to_upper(name)) > 0;
    }

    /**
     * @brief The macro's name AS WRITTEN in printer.cfg, given any casing
     *
     * has_macro() is deliberately case-insensitive, because the gcode command a
     * macro registers is its uppercased alias and that is what users type. Two
     * things are NOT uppercased, though, and both bite silently:
     *
     *   - the status object key, which is the config section verbatim
     *     ("gcode_macro Tool_Offset"), so a subscription or a status lookup
     *     spelled in caps simply never matches; and
     *   - SET_GCODE_VARIABLE's MACRO= value, registered as a mux key on the
     *     config-case name (klippy/extras/gcode_macro.py registers `name`, not
     *     `self.alias`), so a capitalised MACRO= is rejected outright.
     *
     * Anything naming a macro to Klipper rather than calling it must go through
     * here. Empty when no such macro exists.
     */
    [[nodiscard]] std::string macro_config_name(const std::string& name) const {
        auto it = macro_config_names_.find(helix::text_io::to_upper(name));
        return it == macro_config_names_.end() ? std::string{} : it->second;
    }

    /// Record the macros whose bodies reach SAVE_CONFIG / FIRMWARE_RESTART and
    /// friends, directly or through other macros. Computed from
    /// configfile.settings during discovery by
    /// helix::analyze_host_restarting_macros(); stored uppercased like macros_.
    void set_host_restarting_macros(std::unordered_set<std::string> macros) {
        host_restarting_macros_ = std::move(macros);
    }

    /// Whether running this macro takes the host down with it. A name-only
    /// check misses the wrapped case (ZMOD's AUTO_FULL_BED_LEVEL reaches
    /// SAVE_CONFIG two levels down), which is why confirmations ask this.
    [[nodiscard]] bool macro_restarts_host(const std::string& name) const {
        return host_restarting_macros_.count(helix::text_io::to_upper(name)) > 0;
    }

    [[nodiscard]] const std::unordered_set<std::string>& host_restarting_macros() const {
        return host_restarting_macros_;
    }

    /**
     * @brief Read [extruder] filament_diameter and nozzle_diameter
     *
     * A missing, null or non-positive value leaves the current one.
     *
     * @param settings JSON object from a configfile.settings response
     */
    void parse_extruder_dimensions(const nlohmann::json& settings);

    /**
     * @brief Read [stepper_x] / [stepper_y] rotation_distance, gear_ratio and
     * full_steps_per_rotation, the geometry behind a motor's ripple frequencies
     *
     * Replaces both: a section without a numeric rotation_distance leaves that
     * motor unknown.
     *
     * @param settings JSON object from a configfile.settings response
     */
    void parse_stepper_geometry(const nlohmann::json& settings);

    /**
     * @brief Read the firmware pressure advance tower's footprint, [pa_test]
     * size_x / size_y
     *
     * The tower uses its own default unless both are set and positive, as the
     * firmware does.
     *
     * @param settings JSON object from a configfile.settings response
     */
    void parse_pa_test_size(const nlohmann::json& settings);

    /// Record whether the config loads [respond], which echoes RESPOND lines
    /// into the G-code response stream (the First-Layer Coach's strip markers).
    void parse_respond(const nlohmann::json& settings);

    /// Whether [respond] is loaded; nullopt until configfile.settings arrived.
    [[nodiscard]] std::optional<bool> has_respond() const {
        return has_respond_;
    }

    /// [pa_test] size_x / size_y when the config sets both, else nullopt.
    [[nodiscard]] std::optional<std::pair<float, float>> pa_test_size_mm() const {
        return pa_test_size_mm_;
    }

    /// The [pa_test] knobs the tower prints with, the firmware's defaults filling
    /// what the section leaves out; nullopt without the section.
    [[nodiscard]] const std::optional<helix::pa::PaTestConfig>& pa_test_config() const {
        return pa_test_config_;
    }

    [[nodiscard]] std::optional<calibration::ripple::MotorGeometry>
    motor_geometry(calibration::ripple::MotorId m) const {
        return m == calibration::ripple::MotorId::StepperX ? stepper_x_geometry_
                                                           : stepper_y_geometry_;
    }

    /// Read the limits the file-fits-printer check compares a file with.
    /// @param settings JSON object from a configfile.settings response
    void parse_fit_limits(const nlohmann::json& settings) {
        fit_machine_ = fit_machine_from_settings(settings);
    }

    /// The printer's limits from its config; unset until the config was read.
    [[nodiscard]] const std::optional<FitMachine>& fit_machine() const {
        return fit_machine_;
    }

    /// Filament diameter in mm the extruder is configured for.
    [[nodiscard]] float filament_diameter_mm() const {
        return filament_diameter_mm_;
    }

    /**
     * @brief Read the XY points gantry leveling and Z tilt probe
     *
     * From `[quad_gantry_level] points` and `[z_tilt] points`, each a list of
     * [x, y]. A section whose list is missing or has any malformed entry
     * contributes nothing.
     *
     * @param settings JSON object from a configfile.settings response
     */
    void parse_leveling_probe_points(const nlohmann::json& settings);

    /// Configured gantry-leveling / Z-tilt probe points; empty when neither is configured.
    [[nodiscard]] const std::vector<LevelingProbePoint>& leveling_probe_points() const {
        return leveling_probe_points_;
    }

    /**
     * @brief Read the Z probe's XY offset from the nozzle
     *
     * From x_offset/y_offset of the first Klipper Z probe section present:
     * [probe], [bltouch], [smart_effector], [load_cell_probe], Kalico's
     * [dockable_probe], or a [probe_eddy_current <name>]. An axis the section omits is 0, Klipper's
     * default. No such section leaves the offset unknown.
     *
     * @param settings JSON object from a configfile.settings response
     */
    void parse_probe_xy_offset(const nlohmann::json& settings);

    /**
     * @brief stepper_z's position_endstop from a configfile.settings object
     *
     * A number means Z homes on a switch: Klipper's stepper.py reads the option
     * only when the endstop is not a probe's virtual endstop, and only then
     * registers Z_ENDSTOP_CALIBRATE and Z_OFFSET_APPLY_ENDSTOP
     * (klippy/extras/manual_probe.py). A virtual endstop leaves the key out or
     * null, and a kinematics without a [stepper_z] (delta) has no section.
     * 0.0 is a legal endstop, so absence is nullopt rather than a sentinel.
     */
    [[nodiscard]] static std::optional<double>
    read_z_position_endstop(const nlohmann::json& settings);

    /// Record read_z_position_endstop() for z_position_endstop().
    void parse_z_position_endstop(const nlohmann::json& settings) {
        z_position_endstop_ = read_z_position_endstop(settings);
    }

    /// stepper_z's position_endstop in mm; nullopt when Z homes on a probe or
    /// the printer has no [stepper_z].
    [[nodiscard]] std::optional<double> z_position_endstop() const {
        return z_position_endstop_;
    }

    /// Record the calibration results the config already holds
    /// (calibration::results_in_config).
    void parse_calibration_in_config(const nlohmann::json& settings) {
        calibration_in_config_ = calibration::results_in_config(settings);
        heater_controls_in_config_ = calibration::heater_controls_in_config(settings);
    }

    /// Step id to the result its config holds; empty before discovery.
    [[nodiscard]] const calibration::ConfigResults& calibration_in_config() const {
        return calibration_in_config_;
    }

    /// Heater name to the tuned control its config runs; empty before discovery.
    [[nodiscard]] const calibration::HeaterControls& heater_controls_in_config() const {
        return heater_controls_in_config_;
    }

    /// Read whether the firmware runs its print-start macro before streaming
    /// the file (start_macro_injection.h).
    ///
    /// @param settings JSON object from a configfile.settings response
    void parse_start_macro_injection(const nlohmann::json& settings);

    /// True when the firmware runs its print-start macro before the file's first line.
    [[nodiscard]] bool firmware_runs_start_macro_before_file() const {
        return firmware_runs_start_macro_before_file_;
    }

    /// The Z probe's XY offset from the nozzle; nullopt when no probe section is configured.
    [[nodiscard]] const std::optional<ProbeXYOffset>& probe_xy_offset() const {
        return probe_xy_offset_;
    }

    /**
     * @brief Resolve the command that toggles a filament sensor in firmware
     *
     * A [gcode_macro SET_FILAMENT_SENSOR] wrapper must rename the builtin
     * (rename_existing), and a wrapper may treat every call as a user setting
     * and persist it. HelixScreen's toggles are temporary firmware state, not
     * user settings, so they go to the builtin under its renamed name and skip
     * the wrapper's side effects on purpose.
     *
     * @param settings JSON object from a configfile.settings response
     * @return true when a wrapper's rename_existing was found and stored
     */
    bool parse_sensor_toggle_command(const nlohmann::json& settings);

    /// The firmware command for SENSOR=<name> ENABLE=<0|1>. See
    /// parse_sensor_toggle_command().
    [[nodiscard]] std::string sensor_toggle_command() const {
        return sensor_toggle_command_.empty() ? std::string("SET_FILAMENT_SENSOR")
                                              : sensor_toggle_command_;
    }

    /**
     * @brief Record the builtin a [gcode_macro SCREWS_TILT_CALCULATE] wrapper renamed
     *
     * Some firmware replaces SCREWS_TILT_CALCULATE with a macro that answers in its
     * own terms. A printer database entry can then run Klipper's calculation under
     * its renamed name; with no wrapper there is nothing to bypass.
     *
     * @param settings JSON object from a configfile.settings response
     * @return true when a wrapper's rename_existing was found and stored
     */
    bool parse_screws_tilt_builtin(const nlohmann::json& settings);

    /// Klipper's SCREWS_TILT_CALCULATE under the name a wrapper gave it, or empty
    /// when no wrapper replaces the command. See parse_screws_tilt_builtin().
    [[nodiscard]] const std::string& screws_tilt_builtin() const {
        return screws_tilt_builtin_;
    }

    /// Macros reaching a command that leaves the host DOWN, from
    /// helix::analyze_host_halting_macros(); stored uppercased like macros_.
    void set_host_halting_macros(std::unordered_set<std::string> macros) {
        host_halting_macros_ = std::move(macros);
    }

    /// Does this macro reach M112/SHUTDOWN/EMERGENCY_STOP, directly or through
    /// another macro? Separate from macro_restarts_host() because the two differ
    /// in what the user is promised once the rpc comes back dropped.
    [[nodiscard]] bool macro_halts_host(const std::string& name) const {
        return host_halting_macros_.count(helix::text_io::to_upper(name)) > 0;
    }

    [[nodiscard]] const std::unordered_set<std::string>& host_halting_macros() const {
        return host_halting_macros_;
    }

    /// Leveling steps helix_skips.cfg can wrap on this printer, and the ones it
    /// wraps right now; skip_wrappers::wrappable()/active() over configfile.settings.
    void set_skip_wrappers(std::vector<skip_wrappers::Op> wrappable,
                           std::vector<skip_wrappers::Op> active) {
        skip_wrappable_ = std::move(wrappable);
        skip_active_ = std::move(active);
    }

    [[nodiscard]] const std::vector<skip_wrappers::Op>& skip_wrappable() const {
        return skip_wrappable_;
    }

    [[nodiscard]] const std::vector<skip_wrappers::Op>& skip_active() const {
        return skip_active_;
    }

    /// Which signal names this printer's config calls and which forwarders it
    /// has loaded; signal_macros::scan() over configfile.settings.
    void set_signal_macro_scan(signal_macros::SignalMacroScan scan) {
        signal_macro_scan_ = std::move(scan);
    }

    /// nullopt until configfile.settings was read.
    [[nodiscard]] const std::optional<signal_macros::SignalMacroScan>& signal_macro_scan() const {
        return signal_macro_scan_;
    }

    /// Macros that set LEDs, directly or through another macro, from
    /// helix::analyze_led_driving_macros(); stored uppercased like macros_.
    void set_led_driving_macros(std::unordered_set<std::string> macros) {
        led_driving_macros_ = std::move(macros);
    }

    /// Whether the print start or end macro sets LEDs itself. Those fire at the
    /// same state changes LedAutoState reacts to, so the two override each other.
    [[nodiscard]] bool print_macros_drive_leds() const {
        static constexpr const char* NAMES[] = {"PRINT_START",  "START_PRINT", "_PRINT_START",
                                                "_START_PRINT", "PRINT_END",   "END_PRINT",
                                                "_PRINT_END",   "_END_PRINT"};
        for (const char* name : NAMES) {
            if (led_driving_macros_.count(name) > 0) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::string nozzle_clean_macro() const {
        return nozzle_clean_macro_;
    }

    /// @brief Alias for nozzle_clean_macro()
    [[nodiscard]] std::string get_nozzle_clean_macro() const {
        return nozzle_clean_macro_;
    }

    [[nodiscard]] std::string purge_line_macro() const {
        return purge_line_macro_;
    }

    /// @brief Alias for purge_line_macro()
    [[nodiscard]] std::string get_purge_line_macro() const {
        return purge_line_macro_;
    }

    [[nodiscard]] std::string heat_soak_macro() const {
        return heat_soak_macro_;
    }

    /// @brief Alias for heat_soak_macro()
    [[nodiscard]] std::string get_heat_soak_macro() const {
        return heat_soak_macro_;
    }

    [[nodiscard]] bool has_nozzle_clean_macro() const {
        return !nozzle_clean_macro_.empty();
    }

    [[nodiscard]] bool has_purge_line_macro() const {
        return !purge_line_macro_.empty();
    }

    [[nodiscard]] bool has_heat_soak_macro() const {
        return !heat_soak_macro_.empty();
    }

    /**
     * @brief Get detected HelixScreen helper macros
     * @return Set of HELIX_* macro names
     */
    [[nodiscard]] const std::unordered_set<std::string>& helix_macros() const {
        return helix_macros_;
    }

    /**
     * @brief Check if HelixScreen helper macros are installed
     * @return true if any HELIX_* macros were detected
     */
    [[nodiscard]] bool has_helix_macros() const {
        return !helix_macros_.empty();
    }

    /**
     * @brief Check if a specific HelixScreen helper macro exists
     * @param macro_name Full macro name (e.g., "HELIX_BED_MESH_IF_NEEDED")
     * @return true if macro was detected
     */
    [[nodiscard]] bool has_helix_macro(const std::string& macro_name) const {
        return helix_macros_.count(helix::text_io::to_upper(macro_name)) > 0;
    }

    /**
     * @brief Get total number of detected macros
     */
    [[nodiscard]] size_t macro_count() const {
        return macros_.size();
    }

    // ========================================================================
    // Printer Info (populated from server.info / printer.info)
    // ========================================================================

    /**
     * @brief Set printer hostname from printer.info
     */
    void set_hostname(const std::string& hostname) {
        hostname_ = hostname;
    }

    [[nodiscard]] const std::string& hostname() const {
        return hostname_;
    }

    /**
     * @brief Set Klipper software version from printer.info
     */
    void set_software_version(const std::string& version) {
        software_version_ = version;
    }

    [[nodiscard]] const std::string& software_version() const {
        return software_version_;
    }

    /// Moonraker's server.info says printer.print.start takes a per-print
    /// `tools` map (print_start::server_takes_tool_slots()). Read before the
    /// object list is parsed, so parse_objects() keeps it.
    void set_server_takes_print_start_tools(bool takes) {
        server_takes_print_start_tools_ = takes;
    }

    [[nodiscard]] bool server_takes_print_start_tools() const {
        return server_takes_print_start_tools_;
    }

    /**
     * @brief Set Moonraker version from server.info
     */
    void set_moonraker_version(const std::string& version) {
        moonraker_version_ = version;
    }

    [[nodiscard]] const std::string& moonraker_version() const {
        return moonraker_version_;
    }

    /**
     * @brief Take the Klipper version and the Kalico marker from printer.info's result
     *
     * A missing or non-string software_version reads as "unknown". Call after
     * parse_objects(), which clears both.
     */
    void apply_printer_info(const nlohmann::json& result);

    /**
     * @brief Set kinematics type from toolhead subscription
     */
    void set_kinematics(const std::string& kinematics) {
        kinematics_ = kinematics;
    }

    [[nodiscard]] const std::string& kinematics() const {
        return kinematics_;
    }

    /**
     * @brief Set build volume from bed_mesh bounds
     */
    void set_build_volume(const BuildVolume& volume) {
        build_volume_ = volume;
    }

    [[nodiscard]] const BuildVolume& build_volume() const {
        return build_volume_;
    }

    /**
     * @brief Set primary MCU chip type
     */
    void set_mcu(const std::string& mcu) {
        mcu_ = mcu;
    }

    [[nodiscard]] const std::string& mcu() const {
        return mcu_;
    }

    /**
     * @brief Set all MCU chip types (primary + secondary)
     */
    void set_mcu_list(const std::vector<std::string>& mcu_list) {
        mcu_list_ = mcu_list;
    }

    [[nodiscard]] const std::vector<std::string>& mcu_list() const {
        return mcu_list_;
    }

    /**
     * @brief Set OS distribution name from machine.system_info
     */
    void set_os_version(const std::string& os_version) {
        os_version_ = os_version;
    }

    [[nodiscard]] const std::string& os_version() const {
        return os_version_;
    }

    /**
     * @brief Set the OS distribution codename from machine.system_info
     */
    void set_os_codename(const std::string& os_codename) {
        os_codename_ = os_codename;
    }

    [[nodiscard]] const std::string& os_codename() const {
        return os_codename_;
    }

    /**
     * @brief Set host CPU architecture from machine.system_info
     */
    void set_cpu_arch(const std::string& cpu_arch) {
        cpu_arch_ = cpu_arch;
    }

    [[nodiscard]] const std::string& cpu_arch() const {
        return cpu_arch_;
    }

    /**
     * @brief Set MCU version strings (name→version pairs)
     * e.g., {"mcu", "v0.12.0-108-..."}, {"mcu EBBCan", "v0.12.0-..."}
     */
    void set_mcu_versions(const std::vector<std::pair<std::string, std::string>>& mcu_versions) {
        mcu_versions_ = mcu_versions;
    }

    [[nodiscard]] const std::vector<std::pair<std::string, std::string>>& mcu_versions() const {
        return mcu_versions_;
    }

    /**
     * @brief Set all printer objects from Klipper
     */
    void set_printer_objects(const std::vector<std::string>& objects) {
        printer_objects_ = objects;
    }

    [[nodiscard]] const std::vector<std::string>& printer_objects() const {
        return printer_objects_;
    }

    /// True once parse_objects() consumed an objects list: the hardware lists
    /// above are then complete, and an empty one means the printer has none.
    [[nodiscard]] bool objects_reported() const {
        return objects_reported_;
    }

  private:
    // Helper: natural sort — splits on trailing digits so "lane2" < "lane10"
    static void natural_sort(std::vector<std::string>& names);

    // Helper: true when `needle` appears in `name` bounded by underscores or the
    // ends of the string. Klipper macro names are underscore-separated words, so
    // a plain substring test matches far too much: "PID" hits LED_RAPID_FLASH and
    // "HOME" hits STATUS_LED_HOMING, dropping LED macros that are perfectly valid.
    static bool contains_word(const std::string& name, const std::string& needle);

    // Helper: true when name equals one of patterns exactly
    static bool matches_any(const std::string& name, const std::vector<std::string>& patterns) {
        for (const auto& pattern : patterns) {
            if (name == pattern) {
                return true;
            }
        }
        return false;
    }

    struct ClassifiedName {
        std::string name;
        hw::ObjectClass cls;
    };
    /// Holds a json by value, so it is complete only in printer_discovery_parse.cpp, which also
    /// defines the special members that need it.
    struct ClassifiedSection;

    /// Recomputes the bucket lists below from objects_.
    void rebuild_buckets();

    std::vector<ClassifiedName> objects_;     ///< every named object, classified once
    std::vector<ClassifiedSection> sections_; ///< config sections with a known class

    // Hardware lists: views of objects_, rebuilt by rebuild_buckets()
    std::vector<std::string> heaters_;
    std::vector<std::string> fans_;
    std::vector<std::string> load_cells_;
    std::vector<std::string> sensors_;
    std::vector<std::string> leds_;
    std::vector<std::string> steppers_;

    // AMS/MMU discovery
    std::vector<std::string> afc_lane_names_;
    std::vector<std::string> afc_hub_names_;
    std::vector<std::string>
        afc_unit_object_names_; // Full names: "AFC_BoxTurtle Turtle_1", "AFC_OpenAMS AMS_1"
    std::vector<std::string> afc_buffer_names_;   // Buffer suffixes: "TN", "TN1", etc.
    std::vector<std::string> afc_extruder_names_; // [AFC_extruder <name>]: "extruder", ...
    std::vector<std::string> tool_names_;
    std::vector<std::string> non_tool_extruders_; // survives clear()
    bool tool_objects_reported_ = false;
    bool filament_system_lays_out_tools_ = false; // set by register_detected_ams_systems()
    std::vector<int> tool_numbers_;               // Parallel to tool_names_ (order_tools_by_number)
    std::vector<std::string> filament_sensor_names_;
    std::vector<std::string> width_sensor_objects_;
    std::vector<std::string> mmu_encoder_names_;
    std::vector<std::string> mmu_servo_names_;
    std::vector<std::string> ace_object_names_; // filament_hub / ace / ace_instance_N (#1107)

    // Macros
    std::unordered_set<std::string> macros_;
    /// UPPERCASE macro name -> the name as written in printer.cfg. See
    /// macro_config_name().
    std::unordered_map<std::string, std::string> macro_config_names_;
    std::unordered_set<std::string> host_restarting_macros_; ///< Macros that reach a host restart
    std::unordered_set<std::string> host_halting_macros_;    ///< Macros that reach a host halt
    std::unordered_set<std::string> led_driving_macros_;     ///< Macros that set LEDs
    std::vector<skip_wrappers::Op> skip_wrappable_;
    std::vector<skip_wrappers::Op> skip_active_;
    std::optional<signal_macros::SignalMacroScan> signal_macro_scan_;
    std::string sensor_toggle_command_; ///< Empty = the SET_FILAMENT_SENSOR builtin
    std::string screws_tilt_builtin_;   ///< Empty = no SCREWS_TILT_CALCULATE wrapper
    std::unordered_set<std::string> helix_macros_;
    std::string nozzle_clean_macro_;
    std::string purge_line_macro_;
    std::string heat_soak_macro_;

    // Capability flags
    bool has_qgl_ = false;
    bool has_z_tilt_ = false;
    bool has_bed_mesh_ = false;
    bool has_probe_ = false;
    bool has_heater_bed_ = false;
    bool has_mmu_ = false;
    bool has_openams_manager_ = false; ///< oams_manager listed; claim settled from its status
    bool has_snapmaker_ = false;
    bool has_afc_lite_ = false;
    bool has_zmod_afclite_ = false;
    bool has_afc_object_ = false;
    bool has_zmod_color_ = false;
    bool has_tool_changer_ = false;
    /// Filament systems present beside the detected mmu_type_ (a tool changer
    /// carrying another system's lanes).
    std::vector<AmsType> coexisting_systems_;
    bool has_auto_feeding_batch_ = false;
    bool has_pin_watch_ = false;
    std::string pin_watch_object_name_;
    bool has_medusahc_ = false;
    std::string medusahc_object_name_;
    bool has_indx_ = false;
    bool has_lane_status_ = false;
    bool has_save_variables_ = false;
    bool has_mod_params_ = false;
    bool has_spoollink_ = false;
    bool has_pa_adjust_ = false;
    bool has_chamber_heater_ = false;
    bool has_chamber_sensor_ = false;
    std::string chamber_sensor_name_;
    std::string chamber_heater_name_;        ///< Full object name (e.g., "heater_generic chamber")
    std::string chamber_heater_object_name_; ///< Object name only (e.g., "chamber")
    std::string chamber_heater_backend_id_;  ///< "" none, "generic", appliance id
    std::string chamber_diagnostics_object_; ///< status object with diagnostics, "" none
    std::string chamber_filter_fan_pin_;     ///< binary filter fan output_pin, "" none
    std::string chamber_cooling_fan_name_;   ///< Full object name of the chamber temperature_fan
                                             ///< (e.g., "temperature_fan chamber_fan"). Recorded
                                             ///< independent of the heater pick: in COOLING mode
                                             ///< the K2 M141 macro parks the setpoint on this fan's
                                             ///< target, not the heater's.
    float filament_diameter_mm_ = filament::kDefaultDiameterMm; ///< [extruder] filament_diameter
    std::optional<std::pair<float, float>> pa_test_size_mm_;    ///< [pa_test] size_x, size_y
    std::optional<bool> has_respond_;                           ///< [respond] loaded
    std::optional<helix::pa::PaTestConfig> pa_test_config_;     ///< [pa_test] knobs
    std::optional<calibration::ripple::MotorGeometry> stepper_x_geometry_;
    std::optional<calibration::ripple::MotorGeometry> stepper_y_geometry_;
    std::optional<FitMachine> fit_machine_;                 ///< configfile limits for the fit check
    std::vector<LevelingProbePoint> leveling_probe_points_; ///< [quad_gantry_level]/[z_tilt] points
    std::optional<ProbeXYOffset> probe_xy_offset_;          ///< Z probe x_offset/y_offset
    calibration::ConfigResults calibration_in_config_;      ///< From configfile.settings
    calibration::HeaterControls heater_controls_in_config_; ///< From configfile.settings
    std::optional<double> z_position_endstop_;              ///< stepper_z position_endstop (mm)
    bool firmware_runs_start_macro_before_file_ = false;    ///< start_macro_injection.h
    int chamber_fan_resting_deci_ = 0; ///< Cooling fan's configured resting/off target
                                       ///< (decidegrees), from configfile.settings
                                       ///< target_temp. 0 = unknown. M141 S0 returns here.
    std::unordered_map<std::string, int> configured_tool_numbers_;
    fan_tach::TachMap fan_tachometers_;
    fan_heaters::HeaterFanMap heater_fans_;
    std::unordered_map<std::string, double> fan_max_power_; ///< Per-fan max_power from
                                                            ///< configfile.settings, keyed by
                                                            ///< lowercased object name. Used to
                                                            ///< normalize reported fan speeds.
    bool has_led_ = false;
    std::vector<std::string> led_effects_;
    bool has_led_effects_ = false;
    std::vector<std::string> led_macros_;
    bool has_accelerometer_ = false;
    bool has_firmware_retraction_ = false;
    bool has_timelapse_ = false;
    bool has_exclude_object_ = false;
    bool has_screws_tilt_ = false;
    bool has_standard_screws_tilt_ = false;       ///< upstream [screws_tilt_adjust]
    bool has_snapmaker_auto_screws_tilt_ = false; ///< U1 [auto_screws_tilt_adjust]
    int qidi_box_slot_count_ = 0; ///< Count of `box_stepper slot<N>` objects (QIDI Box)
    bool has_klippain_shaketune_ = false;
    bool has_speaker_ = false;
    bool has_fan_feedback_ = false;
    bool is_kalico_ = false;
    bool save_config_takes_restart_param_ = false;
    bool pid_calibrate_takes_tolerance_ = false;
    AmsType mmu_type_ = AmsType::NONE;
    std::vector<DetectedAmsSystem> detected_ams_systems_;

    // Printer info (from server.info / printer.info)
    std::string hostname_;
    std::string software_version_;
    std::string moonraker_version_;
    bool server_takes_print_start_tools_ = false;
    std::string os_version_;
    std::string os_codename_;
    std::string cpu_arch_;
    std::string kinematics_;
    BuildVolume build_volume_;
    std::string mcu_;
    std::vector<std::string> mcu_list_;
    std::vector<std::pair<std::string, std::string>> mcu_versions_;
    std::vector<std::string> printer_objects_;
    bool objects_reported_ = false;
};

} // namespace helix

// Forward declarations for init_subsystems_from_hardware
namespace helix {
class IMoonrakerAPI;
class IMoonrakerClient;
class PrinterState;
} // namespace helix

namespace helix {

/**
 * @brief Initialize subsystems from hardware discovery
 *
 * Initializes AMS backend, filament sensor manager, and standard macros
 * based on discovered hardware.
 *
 * @param hardware Hardware discovery results
 * @param api IMoonrakerAPI instance
 * @param client MoonrakerClient instance
 */
void init_subsystems_from_hardware(const PrinterDiscovery& hardware, IMoonrakerAPI* api,
                                   IMoonrakerClient* client);

/// Re-reads the settings a preset can change after startup already loaded them: the
/// filament, probe and width sensor config (a preset assigns sensor roles after discovery)
/// and the audio settings (a preset can ship sound off). Every path that applies a preset
/// calls this, or those keep their pre-preset values until the next restart.
/// UI thread only.
void reload_settings_after_preset();

/// Saves Klipper's hostname for the active printer, writing only when it changed. The
/// connection-failed prompt re-finds the printer over mDNS by it (#1217).
void remember_printer_hostname(const std::string& hostname);

/**
 * @brief Case-insensitive search of Klipper object names
 *
 * A leading '^' pins the pattern to the start of a name and a trailing '$'
 * to its end, so "^box$" names exactly the object "box" and not a
 * "gcode_macro BOX_UNLOAD" that contains it. Shared by detection heuristics
 * (object_exists) and probe-preparation rules.
 */
[[nodiscard]] bool has_pattern(const std::vector<std::string>& objects, const std::string& pattern);

} // namespace helix

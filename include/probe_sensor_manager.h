// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/subject.h"
#include "probe_sensor_types.h"
#include "sensor_manager.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace helix::sensors {

/**
 * @brief Native Klipper probes (probe, bltouch, smart_effector, probe_eddy_current,
 *        beacon, cartographer, plus the config-only load_cell_probe and dockable_probe).
 *
 * Discovery, roles, enabled state, persistence and publishing come from
 * SensorManager. This class owns what is probe-specific: the per-type status
 * object and fields, the Z offset seeded from the configfile, the Klicky macro
 * upgrade, the single-probe Z_PROBE default and the z_offset subject.
 *
 * Status keys read: last_z_result (or, where it is missing, last_probe_position),
 * last_query (the last QUERY_PROBE result) and z_offset. Which object carries them differs per
 * type. Mainline modules do not publish z_offset, so it is seeded from the configfile; the Creality
 * K1/K2 and QIDI forks publish it on their probe. Per-type table: docs/devel/SENSOR_MANAGEMENT.md.
 *
 * @note Switch sensors configured as probes are handled by the filament
 *       manager, not this manager.
 */
class ProbeSensorManager : public SensorManager {
  public:
    static ProbeSensorManager& instance();

    /// Typed view of the entries, one config per physical probe.
    [[nodiscard]] std::vector<ProbeSensorConfig> get_sensors() const;

    /// The probe that finds Z: the enabled Z_PROBE holder; else the sensor behind
    /// Klipper's probe object (register_as_probe honored); else the only sensor;
    /// else none. The two fallbacks skip a sensor whose none the user chose
    /// (role_user_set). Every "which probe" question asks this, never get_sensors()[0].
    [[nodiscard]] std::optional<ProbeSensorConfig> active_probe() const;

    /// Z offset in mm of the active probe when it is enabled and available, or 0.0
    /// when there is none.
    [[nodiscard]] float get_z_offset() const;

    /// Whether that probe's Z offset is known: its status published one or a config
    /// section configures it. An unknown offset is not a zero one.
    [[nodiscard]] bool has_z_offset() const;

    /// Whether the active probe is set up to find Z by touching the bed (touch_z),
    /// which sets the nozzle height itself.
    [[nodiscard]] bool z_probe_sets_z_by_touch() const;

    /// Whether the nozzle itself may touch the bed while the printer homes or probes,
    /// so it wants to be warm: stuck plastic on the tip spoils the reading. True also
    /// when that cannot be told: no known probe, a generic [probe] with no XY offset
    /// or an unread one (a Voron Tap reads as one), or Eddy NG, whose tap mode the
    /// status does not state. A generic [probe] mounted beside the nozzle is not it.
    [[nodiscard]] bool nozzle_may_touch_bed(const PrinterDiscovery& hw) const;

    /// Z offset subject: mm x 1000, -1 when there is no enabled, available active probe.
    [[nodiscard]] lv_subject_t* get_probe_z_offset_subject();

    /// Override the probe type for the primary probe sensor.
    /// Called by PrinterState after printer detection identifies a specific probe type
    /// that can't be inferred from Klipper object names alone (e.g., prtouch_v2 registers
    /// as generic "probe"). The override is kept and applied again on every later
    /// discover(), which re-derives types from object names; STANDARD clears it.
    void set_probe_type_override(ProbeSensorType type);

    /// Every probe subscription: the per-type object and its fields. Each probe the
    /// object list keeps is mapped to the object its module publishes on; types
    /// without a usable last_query skip it. z_offset and name are requested
    /// everywhere; a module without one answers null.
    [[nodiscard]] nlohmann::json extra_subscriptions(const PrinterDiscovery& hw) const override;

  protected:
    void register_subjects(SubjectManager& subjects) override;
    void refresh_subjects() override;
    bool parse_status(const nlohmann::json& status) override;
    void on_discovered(const PrinterDiscovery& hw) override;
    void on_entries_changed() override;

  private:
    friend class ProbeSensorManagerTestAccess;

    ProbeSensorManager();
    static Options make_options();

    /// Mutex held: the entry active_probe() describes, or nullptr.
    [[nodiscard]] const SensorEntry* active_entry_locked() const;

    /// Mutex held: the active probe's reading when it is enabled and available, or nullptr.
    [[nodiscard]] const ProbeSensorState* z_probe_reading_locked() const;

    /// Mutex held: give the first STANDARD probe the printer database's type.
    /// Returns whether an entry changed.
    bool apply_type_override_locked();

    std::map<std::string, ProbeSensorState> readings_; ///< by klipper_name
    /// The probe object that config-only sections folded into, and the
    /// configured z_offset of each of those sections, by section name.
    std::string folded_probe_;
    /// The entry behind Klipper's probe object, empty when none or ambiguous.
    std::string probe_object_owner_;
    std::map<std::string, float> folded_z_offsets_;
    helix::Subject z_offset_{};
    /// From the printer database; STANDARD = none.
    ProbeSensorType type_override_ = ProbeSensorType::STANDARD;
};

} // namespace helix::sensors

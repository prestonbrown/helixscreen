// Copyright (C) 2025-2026 356C LLC
// tests/test_helpers/cfs_test_access.h
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_backend_cfs.h"
#include "ams_error.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "helix_shared_callback.h"
#include "json_fwd.h"
#include "test_helpers/seeded_override.h"

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace helix {

// Friend-class shim for AmsBackendCfs -- declared as friend in the backend
// header (`friend class helix::CfsTestAccess;`). Gives tests narrow accessors for
// private override state and the homing-dispatch surface without going
// through the public get_slot_info path (which layers apply_overrides on top
// and obscures what the internal maps actually hold), and without widening
// any member's access level in production code just to let a test reach it.
class CfsTestAccess {
  public:
    /// Runs only the startup store load: a null client skips the initial query.
    static void start_load(helix::printer::AmsBackendCfs& b) {
        b.on_started();
        // The store's first read lands through the update queue.
        helix::ui::UpdateQueue::instance().drain();
    }

    static void seed_override(helix::printer::AmsBackendCfs& b, int slot_index,
                              const helix::ams::FilamentSlotOverride& ovr) {
        {
            std::lock_guard<std::mutex> lock(b.mutex_);
            b.overrides_[slot_index] = ovr;
        }
        // The backend's own init files both stores together; a fixture that
        // wrote only this map would leave the lane reading empty.
        helix::test::file_override_as_lane_records(b, slot_index, ovr);
    }
    static std::optional<helix::ams::FilamentSlotOverride>
    get_override(const helix::printer::AmsBackendCfs& b, int slot_index) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        auto it = b.overrides_.find(slot_index);
        if (it == b.overrides_.end())
            return std::nullopt;
        return it->second;
    }
    static void inject_override_store(helix::printer::AmsBackendCfs& b,
                                      std::unique_ptr<helix::ams::FilamentSlotOverrideStore> s) {
        b.override_store_ = std::move(s);
        // A backend that never started has bound no sink for the tracker's
        // baseline writes; one that did already follows this pointer.
        helix::ams::bind_fingerprint_persistence(b.rfid_tracker_, b.override_store_, b.overrides_);
    }
    /// Put a whole Spoolman link on the live slot — the shape a linked slot
    /// carries. The persisted override record has no filament-id field, so
    /// the live slot is the only half of a link a test can seed whole.
    /// Slot index is the GLOBAL index, matching clear_slot_override.
    static bool seed_live_spoolman_link(helix::printer::AmsBackendCfs& b, int slot_index,
                                        int spool_id, int filament_id, int vendor_id) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        SlotInfo* slot = b.system_info_.get_slot_global(slot_index);
        if (!slot)
            return false;
        slot->spoolman_id = spool_id;
        slot->spoolman_filament_id = filament_id;
        slot->spoolman_vendor_id = vendor_id;
        slot->spool_name = "Linked Spool";
        return true;
    }
    /// Put a lane pressure advance K on the live slot (global index).
    static bool seed_live_color_name_and_weight(helix::printer::AmsBackendCfs& b, int slot_index,
                                                const char* color_name, float total_g) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        SlotInfo* slot = b.system_info_.get_slot_global(slot_index);
        if (!slot)
            return false;
        slot->color_name = color_name;
        slot->total_weight_g = total_g;
        return true;
    }
    static bool seed_live_pressure_advance(helix::printer::AmsBackendCfs& b, int slot_index,
                                           float k) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        SlotInfo* slot = b.system_info_.get_slot_global(slot_index);
        if (!slot)
            return false;
        slot->pressure_advance = k;
        slot->pressure_advance_nozzle_mm = 0.4f;
        slot->pressure_advance_source = "user";
        return true;
    }
    static std::optional<std::string> last_rfid_uid(const helix::printer::AmsBackendCfs& b,
                                                    int slot_index) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        return b.rfid_tracker_.baseline(slot_index);
    }
    static helix::printer::CfsMacroVariant macro_variant(const helix::printer::AmsBackendCfs& b) {
        return b.macro_variant_;
    }
    // Seed the nozzle-loaded signal + preloaded-slot index used by change_tool's
    // WITH/WITHOUT-material selection (#968 Phase 2). filament_loaded reflects
    // filament physically at the nozzle; current_slot can be a *preloaded*
    // (cassette) slot with the nozzle still empty on K1 CFS.
    static void set_loaded_state(helix::printer::AmsBackendCfs& b, bool filament_loaded,
                                 int current_slot) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        b.system_info_.filament_loaded = filament_loaded;
        b.system_info_.current_slot = current_slot;
    }
    // Seed only the seated bay (current_slot) for tests that pin the seated
    // lane independently of the nozzle-loaded flag (e.g. the
    // toolhead-unaccounted gate, which reads the pair separately).
    /// The latched stock-dialect declaration itself, not is_bypass_active() —
    /// that ORs in `current_slot == -2` and so cannot tell a live derivation
    /// from the flag that permits one.
    static bool bypass_declared(const helix::printer::AmsBackendCfs& b) {
        return b.bypass_declared_;
    }

    /// What a read of the bypass declaration finding @p declared does.
    static bool adopt_bypass_declaration(helix::printer::AmsBackendCfs& b, bool declared) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        return b.adopt_bypass_declaration_locked(declared);
    }

    static void mark_running(helix::printer::AmsBackendCfs& b) {
        b.running_ = true;
    }

    static void set_seated_bay(helix::printer::AmsBackendCfs& b, int slot) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        b.system_info_.current_slot = slot;
    }
    static void set_macro_variant_k1(helix::printer::AmsBackendCfs& b) {
        b.macro_variant_ = helix::printer::CfsMacroVariant::K1;
    }
    static void set_macro_variant_k2(helix::printer::AmsBackendCfs& b) {
        b.macro_variant_ = helix::printer::CfsMacroVariant::K2;
    }
    static void set_macro_variant_fork(helix::printer::AmsBackendCfs& b) {
        b.macro_variant_ = helix::printer::CfsMacroVariant::Fork;
    }
    // Seed the flat-schema state a real payload would have latched: schema,
    // Fork dialect, and the external spool entry's slots[] index (-1 = no
    // external entry in the payload). Lets enable_bypass's Fork branch be
    // exercised without a live box frame.
    static helix::printer::CfsSchema schema(const helix::printer::AmsBackendCfs& b) {
        return b.schema_;
    }
    static void set_flat_fork(helix::printer::AmsBackendCfs& b, int external_index) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        b.schema_ = helix::printer::CfsSchema::Flat;
        b.macro_variant_ = helix::printer::CfsMacroVariant::Fork;
        b.external_slot_index_ = external_index;
        b.system_info_.supports_bypass = external_index >= 0;
    }
    // Seed N connected CFS units (unit_index 0..N-1) so device-action code that
    // iterates system_info_.units (e.g. refresh_rfid → BOX_INFO_REFRESH) has
    // addressable units without a live Moonraker parse.
    static void set_connected_units(helix::printer::AmsBackendCfs& b, int count) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        b.system_info_.units.clear();
        for (int u = 0; u < count; ++u) {
            AmsUnit unit;
            unit.unit_index = u;
            unit.connected = true;
            unit.slot_count = 4;
            unit.first_slot_global_index = u * 4;
            b.system_info_.units.push_back(std::move(unit));
        }
    }

    /// The print lifecycle as the backend's observer reports it.
    static void set_print_lifecycle(helix::printer::AmsBackendCfs& b, PrintState now) {
        b.on_print_lifecycle_changed(now);
    }

    /// The Klipper restart handler (protected on the backend).
    static void klipper_restarted(helix::printer::AmsBackendCfs& b) {
        b.on_klipper_restarted();
    }

    /// Seed the toolhead filament switch. `seen` distinguishes "the sensor has
    /// published a real boolean" from "we have only the default", which is the
    /// difference between a verdict and Unverifiable.
    static void set_filament_sensor(helix::printer::AmsBackendCfs& b, bool seen, bool detected) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        b.filament_sensor_seen_ = seen;
        b.last_filament_detected_ = detected;
        b.system_info_.filament_loaded = detected;
    }

    static void call_on_started(helix::printer::AmsBackendCfs& b) {
        b.on_started();
        // The store's first read lands through the update queue.
        helix::ui::UpdateQueue::instance().drain();
    }

    /// The configfile query's answer, as configfile.settings.
    static void answer_unit_registration(helix::printer::AmsBackendCfs& b,
                                         const nlohmann::json& settings) {
        b.apply_unit_registration(helix::cfs::has_registered_unit(settings)
                                      ? helix::printer::AmsBackendCfs::UnitRegistration::Registered
                                      : helix::printer::AmsBackendCfs::UnitRegistration::None);
    }
    /// The configfile query sent and not yet answered.
    static void await_unit_registration(helix::printer::AmsBackendCfs& b) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        b.unit_registration_ = helix::printer::AmsBackendCfs::UnitRegistration::Unknown;
    }
    static void expire_unit_settle(helix::printer::AmsBackendCfs& b) {
        b.finish_unit_settle();
    }
};

/// A CFS whose filament scripts reach nothing: `dispatched` records them, and each runs until the
/// test ends it. Every other command lands in `captured`.
class HeldScriptCfs : public helix::printer::AmsBackendCfs {
  public:
    using AmsBackendCfs::AmsBackendCfs;
    using AmsBackendCfs::execute_gcode;

    AmsError execute_gcode(const std::string& gcode) override {
        captured.push_back(gcode);
        return AmsErrorHelper::success();
    }
    AmsError execute_gcode(const std::string& gcode, SharedCallback<void()>,
                           SharedCallback<void(const MoonrakerError&)>, bool /*silent*/) override {
        captured.push_back(gcode);
        return AmsErrorHelper::success();
    }

    /// Klipper has run all of the script.
    void end_script() {
        std::exchange(script_ran_, nullptr)();
    }
    /// The script's answer is @p err.
    void fail_script(const MoonrakerError& err) {
        std::exchange(script_failed_, nullptr)(err);
    }

    std::vector<std::string> dispatched;
    std::vector<std::string> captured;

  protected:
    AmsError send_job(const JobPlan& plan, SharedCallback<void()> ran,
                      SharedCallback<void(const MoonrakerError&)> failed,
                      SharedCallback<void(const MoonrakerError&)> not_sent,
                      SharedCallback<bool()> still_wanted) override {
        if (plan.action == AmsAction::IDLE) {
            return AmsBackendCfs::send_job(plan, ran, failed, not_sent, still_wanted);
        }
        dispatched.push_back(plan.gcode);
        script_ran_ = std::move(ran);
        script_failed_ = std::move(failed);
        return AmsErrorHelper::success();
    }

  private:
    SharedCallback<void()> script_ran_;
    SharedCallback<void(const MoonrakerError&)> script_failed_;
};
} // namespace helix

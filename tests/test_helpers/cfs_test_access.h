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

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace helix {

// Friend-class shim for AmsBackendCfs -- declared as friend in the backend
// header (`friend class helix::CfsTestAccess;`). Gives tests narrow accessors for
// private override state and the homing-dispatch surface without going
// through the public get_slot_info path (which layers apply_overrides on top
// and obscures what the internal maps actually hold), and without widening
// any member's access level in production code just to let a test reach it.
class CfsTestAccess {
  public:
    // dispatch_action_script is private; the homing/unwind cases drive it
    // directly because the branch under test is its failure disposition, not
    // the operation that chose the script.
    static AmsError dispatch_action_script(helix::printer::AmsBackendCfs& b, std::string gcode) {
        return b.dispatch_action_script(std::move(gcode));
    }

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
    static void erase_override(helix::printer::AmsBackendCfs& b, int slot_index) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        b.overrides_.erase(slot_index);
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

    static void set_bypass_declared(helix::printer::AmsBackendCfs& b, bool declared) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        b.bypass_declared_ = declared;
        b.system_info_.supports_bypass = true;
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
    static void set_last_rfid_uid(helix::printer::AmsBackendCfs& b, int slot_index,
                                  const std::string& uid) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        b.rfid_tracker_.observe(slot_index, uid);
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

    /// Call the REAL dispatch_action_script implementation directly. The
    /// caller does not subclass AmsBackendCfs to reach this -- the virtual
    /// stays private, and this friend shim is the one sanctioned way in.
    static AmsError call_dispatch_action_script(helix::printer::AmsBackendCfs& b,
                                                std::string gcode) {
        return b.dispatch_action_script(std::move(gcode));
    }

    /// Send @p gcode through the base dispatcher's caller-policy branch (the
    /// one CFS takes: an on_error, silent=false) with a caller-chosen
    /// on_complete, so a test can watch where and when completion runs.
    static AmsError dispatch_with_completion(helix::printer::AmsBackendCfs& b, std::string gcode,
                                             helix::SharedCallback<void()> on_complete) {
        return b.ensure_homed_then(
            std::move(gcode), std::move(on_complete), [](const MoonrakerError&) {},
            IMoonrakerAPI::kAmsOperationTimeoutMs,
            /*skip_homing=*/true, /*silent=*/false);
    }

    /// Put the backend in the state dispatch leaves it in: action set, phase
    /// tracker armed with the latched intent. Mirrors do_load_filament /
    /// do_unload_filament without needing a live Moonraker.
    static void force_phase_intent(helix::printer::AmsBackendCfs& b, AmsAction op) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        b.system_info_.action = op;
        b.begin_phase_tracking();
    }

    /// The print lifecycle as the backend's observer reports it.
    static void set_print_lifecycle(helix::printer::AmsBackendCfs& b, PrintState now) {
        b.on_print_lifecycle_changed(now);
    }

    /// The Klipper restart handler (protected on the backend).
    static void klipper_restarted(helix::printer::AmsBackendCfs& b) {
        b.on_klipper_restarted();
    }

    static bool phase_active(const helix::printer::AmsBackendCfs& b) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        return b.phase_tracker_.active;
    }

    /// Read back the bypass flag do_unload_filament latched on the phase
    /// tracker. The verdict for a bypass unload hangs off this, and nothing on
    /// the public surface reports which script actually went out.
    static bool phase_bypass_unload(const helix::printer::AmsBackendCfs& b) {
        std::lock_guard<std::mutex> lock(b.mutex_);
        return b.phase_tracker_.bypass_unload;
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

    /// Run the real completion path (the gcode-script success callback body),
    /// including phase verification.
    static void complete_action(helix::printer::AmsBackendCfs& b) {
        b.finish_action();
    }

    /// Run the real failure path of the action script (the gcode-script error
    /// callback body, without its unwind sends).
    static void fail_action(helix::printer::AmsBackendCfs& b, const MoonrakerError& err) {
        b.abort_action_state(err);
    }

    /// Run the real on_started (declaration restore + initial query; the
    /// Moonraker query itself is null-guarded in test constructions).
    /// on_started() with the store's first read left unlanded on the queue.
    static void call_on_started_unread(helix::printer::AmsBackendCfs& b) {
        b.on_started();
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
} // namespace helix

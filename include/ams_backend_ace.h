// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#if HELIX_HAS_ACE

#include "ace_slot_parse.h"
#include "ace_status_parse.h"
#include "ams_bypass_policy.h"
#include "ams_dryer.h"
#include "ams_loaded_lane_key.h"
#include "ams_subscription_backend.h"
#include "async_lifetime_guard.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_binding.h"
#include "moonraker_types.h"
#include "vendor_state_push.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace helix {

/**
 * @file ams_backend_ace.h
 * @brief ACE (Anycubic ACE Pro) backend implementation
 *
 * Implements the AmsBackend interface for AnyCubic ACE Pro systems
 * using the ValgACE/BunnyACE/DuckACE Klipper drivers.
 *
 * Primary path (ValgACE): Subscribes to the `ace` Klipper object via
 * standard Moonraker WebSocket. ValgACE implements get_status() which
 * returns combined state in a single object.
 *
 * Fallback path (BunnyACE/DuckACE): If the initial query returns empty
 * data (driver lacks get_status()), falls back to REST polling via the
 * ace_status.py Moonraker bridge at /server/ace/ endpoints.
 *
 * G-code Commands:
 * - ACE_CHANGE_TOOL TOOL={n}  - Load filament from slot n (-1 to unload)
 * - ACE_START_DRYING TEMP={t} DURATION={m}  - Start drying
 * - ACE_STOP_DRYING           - Stop drying
 *
 * Thread Model:
 * - Primary: WebSocket subscription callbacks on background thread
 * - Fallback: REST polling thread at ~500ms interval, 2 s with nothing under way
 * - State is cached under mutex protection (inherited from AmsSubscriptionBackend)
 */
class AceTestAccess;

class AmsBackendAce : public AmsSubscriptionBackend,
                      public helix::IDryer,
                      public helix::ILoadedLaneKey {
  public:
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::IDryer>()) {
            return static_cast<helix::IDryer*>(this);
        }
        if (tag == helix::type_tag<helix::ILoadedLaneKey>()) {
            return static_cast<helix::ILoadedLaneKey*>(this);
        }
        return AmsSubscriptionBackend::capability(tag);
    }

    /// The tool number, which the ace status names as `current_index`.
    [[nodiscard]] std::string loaded_lane_key(int /*slot*/, int tool) const override {
        return tool >= 0 ? std::to_string(tool) : std::string();
    }

    AmsBackendAce(IMoonrakerAPI* api, helix::IMoonrakerClient* client);

    ~AmsBackendAce() override;

    /// The status objects ACE pushes, as a `printer.objects.subscribe` objects map:
    /// every detected ACE object name (the community drivers, native GoKlipper
    /// `filament_hub`, or the ACEPRO driver's `ace_instance_N`), falling back to `ace`.
    /// Empty unless @p hw detected ACE.
    [[nodiscard]] static nlohmann::json required_status_objects(const helix::PrinterDiscovery& hw);

    // Type

    [[nodiscard]] AmsType get_type() const override {
        return AmsType::ACE;
    }

    // ACE uses ACE_CHANGE_TOOL TOOL=n, not the U1 Tn/SM_PRINT_* families
    // GcodeToolRemapper handles. Remap disabled until that command family is
    // implemented + validated on a real ACE file.
    [[nodiscard]] RemapStrategy get_remap_strategy() const override {
        return RemapStrategy::None;
    }

    // State Queries

    [[nodiscard]] AmsSystemInfo get_system_info() const override;

    // Path Visualization

    [[nodiscard]] PathTopology get_topology() const override;
    [[nodiscard]] PathSegment get_filament_segment() const override;
    [[nodiscard]] PathSegment get_slot_filament_segment(int slot_index) const override;
    [[nodiscard]] PathSegment infer_error_segment() const override;

    /// Constant capability answers; see BackendTraits.
    static constexpr BackendTraits kTraits = [] {
        BackendTraits t;
        // Every parse path that resolves the seated slot stamps
        // SlotStatus::LOADED on it (see apply_seated_slot_stamp_locked), so the
        // per-slot status answers the per-slot question (#1199).
        t.has_per_slot_loaded_authority = true;
        t.has_environment_sensors = true;
        // ACE has no "select without loading": do_select_slot() forwards to
        // do_load_filament(), so a select pushes filament through the hotend.
        t.select_slot_moves_toolhead = true;
        return t;
    }();
    [[nodiscard]] BackendTraits traits() const override {
        return kTraits;
    }

    // Filament Operations

  protected:
    // Gated by AmsSubscriptionBackend's NVI wrapper — these run only once the
    // print-active check has passed.
    AmsError do_load_filament(int slot_index) override;
    AmsError do_unload_filament(int slot_index) override;
    AmsError do_select_slot(int slot_index) override;
    AmsError do_change_tool(int tool_number) override;

  public:
    // Recovery Operations

    AmsError recover() override;
    AmsError reset() override;
    /// ACE_RESET and ACE_RECOVER belong to the community drivers; native
    /// GoKlipper (`filament_hub`) has neither, so reset() and recover() refuse
    /// there.
    [[nodiscard]] bool reset_available() const override;
    [[nodiscard]] bool recover_available() const override {
        return reset_available();
    }
    /// Every ACE operation is one ACE_CHANGE_TOOL holding Klipper's gcode queue
    /// to its end. A TOOL=-1 sent meanwhile runs after it and unloads what it
    /// loaded, so no Abort is offered.
    [[nodiscard]] bool can_cancel_operation() const override {
        return false;
    }

  protected:
    AmsError do_cancel() override;

  public:
    /// Also forgets the toolchange target the driver last stated, so the next
    /// frame cannot re-raise the toolchange the restart already ended.
    void on_klipper_restarted() override;
    /// Asks again who writes lane_data: the config is read anew at every start.
    void on_klippy_ready() override;
    void on_klippy_not_ready() override;

    /// The namespace HelixScreen keeps its lane records in while the ACEPRO
    /// driver writes lane_data. Listed in private_lane_record_namespaces().
    static constexpr const char* kOverrideNamespace = "helix-screen-ace-overrides";
    /// Also false until the driver's config says where the records live.
    [[nodiscard]] bool lane_records_ready() const override {
        return !lane_records_homeless_ && AmsSubscriptionBackend::lane_records_ready();
    }

    // Configuration

    AmsError apply_user_edit(int slot_index, const SlotInfo& info) override;

    /// Without the ACEPRO driver no edit reaches the hub, so the lane record
    /// is a lane's only identity.
    [[nodiscard]] bool lane_record_is_only_identity() const override;

    /// A bay's last identified tag read (rfid true, or 2): material, colour and
    /// the temperatures the frame carried. Dropped when the bay empties or a
    /// finished read finds no tag.
    [[nodiscard]] std::optional<helix::ams::TagReading> tag_reading(int slot_index) const override;

    /// Clear Spool's lane half; on ACEPRO it waits for the hub's own clear
    /// when one is still out.
    void clear_slot_override(int slot_index) override;

    // clear_slot_override()'s ACE half: the user's temperature claims go with
    // the override. ACE firmware doesn't populate brand / spool_name /
    // spoolman_* / weights / color_name, so the base clears them all; color and
    // material come back from the hub's kept reading (on ACEPRO they stay until
    // the hub's next frame). The hardware-event detector runs the clear once an
    // EMPTY -> present transition confirms a physical swap.
    void after_override_cleared_locked(int slot_index, SlotInfo& slot) override;

    /// Keeps the seated slot's LOADED mark over the repaint. On ACEPRO, whose
    /// frames carry the slots only when the inventory changes, it paints all but
    /// material and color: those stay as the hub's inventory last stated them.
    void repaint_slot_from_lane(int slot_index) override;
    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;

    // Nothing here can re-aim a tool: the backend declares RemapStrategy::None
    // and owns no editable tool->slot table.
    [[nodiscard]] std::vector<int> get_tool_mapping() const override;

    /// T<n> loads slot_for_tool_locked(n): the slot whose ACEPRO tool number is
    /// n, or slot n on a driver that publishes no tool numbers.
    [[nodiscard]] helix::FirmwareRouting firmware_default_routing() const override;

    // Bypass Mode
    //
    // The ACE Pro has no bypass selector of its own. What some rigs have is a
    // master switch that disables the whole ACE path so a fifth spool can be
    // fed to the toolhead by hand, published as `ace_pro_enabled`. Its
    // PRESENCE is the capability; its VALUE is the state, inverted — the ACE
    // path being off is what bypass means here
    // (prestonbrown/helixscreen#1677).
    //
    // There is no native command for it, so the switch is thrown by macros.
    // Driving the underlying pin directly would skip the unload-first and
    // refuse-during-print guards those macros exist to enforce, so a rig that
    // names no macros reports no bypass rather than offering a control with
    // nothing safe behind it.

    AmsError enable_bypass() override;
    AmsError disable_bypass() override;
    [[nodiscard]] bool is_bypass_active() const override;

    /// The macros that throw the ACE master switch, resolved from discovery
    /// with a user override. Empty names mean this rig cannot bypass.
    void set_bypass_macros(helix::BypassMacros macros);

    /// The bypass macros and the ACEPRO driver's `ace_instance_N` objects, from discovery.
    void set_discovery(const helix::PrinterDiscovery& discovery) override;

    // Environment Sensors & Dryer Control (ACE Pro has built-in dryer + temp)

    [[nodiscard]] DryerInfo get_dryer_info(int unit = 0) const override;
    AmsError start_drying(float temp_c, int duration_min, int fan_pct = -1, int unit = 0) override;
    AmsError stop_drying(int unit = 0) override;
    AmsError update_drying(float temp_c = -1, int duration_min = -1, int fan_pct = -1,
                           int unit = 0) override;

    // Device Actions

    [[nodiscard]] std::vector<helix::printer::DeviceSection> get_device_sections() const override;
    [[nodiscard]] std::vector<helix::printer::DeviceAction> get_device_actions() const override;
    AmsError do_execute_device_action(const std::string& action_id, const std::any& value) override;

    // Endless Spool

    /// Available only once the driver has published `endless_spool_enabled`.
    /// Read-only: the driver derives its swap target from the match mode and
    /// the inventory, so there is no per-slot backup to write.
    [[nodiscard]] helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const override;

    /// The groups the current match mode induces over the ready slots.
    [[nodiscard]] helix::printer::EndlessSpoolConfig get_endless_spool_config() const override;

  protected:
    /// ACE_ENABLE_ENDLESS_SPOOL / ACE_DISABLE_ENDLESS_SPOOL.
    AmsError apply_endless_spool_enabled(bool enabled) override;

    // AmsSubscriptionBackend hooks

    void handle_status(const nlohmann::json& status) override;
    void on_lane_records_read_locked() override;
    /// The slot a record that came or went repaints between two frames. None on
    /// ACEPRO: the hub's own inventory is what shows, as its next frame states it.
    SlotInfo* cached_slot_locked(int slot_index) override;
    /// A hub states material and color only, so every other field goes unless
    /// a source or the staged record states it. Material and color go the same
    /// way once the hub has stated the slot.
    void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) override;
    [[nodiscard]] bool publishes_firmware_copies() const override {
        return true;
    }
    [[nodiscard]] std::optional<helix::ams::Observation>
    firmware_identity_locked(int slot_index) const override;
    const char* backend_log_tag() const override {
        return "[ACE]";
    }
    void on_started() override;
    void on_stopping() override;

    // Every command goes out through one of these, so each one notes the activity that puts
    // the REST poll back on its full rate.
    AmsError execute_gcode(const std::string& gcode) override {
        rest_activity_.store(true);
        return AmsSubscriptionBackend::execute_gcode(gcode);
    }
    AmsError execute_gcode(const std::string& gcode,
                           helix::SharedCallback<void()> on_complete) override {
        rest_activity_.store(true);
        return AmsSubscriptionBackend::execute_gcode(gcode, std::move(on_complete));
    }
    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> on_complete,
                           helix::SharedCallback<void(const MoonrakerError&)> on_error,
                           bool silent) override {
        rest_activity_.store(true);
        return AmsSubscriptionBackend::execute_gcode(gcode, std::move(on_complete),
                                                     std::move(on_error), silent);
    }

    // Response handling (protected for unit testing): each reads its payload
    // through helix::ace (ace_status_parse.h) and applies it under mutex_.

    /**
     * @brief Parse /server/ace/info response (REST fallback path)
     * @param data JSON response data
     */
    void parse_info_response(const nlohmann::json& data);

    /**
     * @brief Parse /server/ace/status response (REST fallback path)
     * @param data JSON response data
     * @return true if state changed (emit event)
     */
    bool parse_status_response(const nlohmann::json& data);

    /**
     * @brief Parse /server/ace/slots response (REST fallback path)
     * @param data JSON response data
     * @return true if state changed (emit event)
     */
    bool parse_slots_response(const nlohmann::json& data);

    /**
     * @brief Parse combined ace Klipper object data (WebSocket subscription path)
     *
     * ValgACE's get_status() returns all state in one object: model, firmware,
     * status, slots, dryer, etc. This handles that combined format.
     *
     * @param data JSON data from the ace Klipper object
     * @param unit The unit the object describes: N for the ACEPRO driver's
     *        `ace_instance_N`; kNotAnInstance (unit 0) for the ACEPRO
     *        manager and every single-object driver
     */
    void parse_ace_object(const nlohmann::json& data, int unit = kNotAnInstance);

    /// parse_ace_object's unit for an object that is no `ace_instance_N`.
    static constexpr int kNotAnInstance = -1;

  private:
    friend class AceTestAccess;

    /// Apply one object's parsed delta to unit @p unit (see parse_ace_object).
    /// Caller holds mutex_.
    void apply_ace_object_locked(const helix::ace::ObjectDelta& d, int unit);

    /// Keep or drop bay @p slot_index's tag reading from one frame's slot
    /// @p entry (its tag read, material, colour and temperatures) and
    /// @p present. Caller holds mutex_.
    void note_tag_frame_locked(int slot_index, const helix::ace::SlotDelta& entry,
                               std::optional<bool> present);

    /// File @p hub as @p slot_index's Firmware reading. On a driver that
    /// stores no edit (anything but ACEPRO) the colour, material and brand the
    /// lane record states stand over the hub's memory. The reading as stated is
    /// kept in hub_readings_. Caller holds mutex_.
    void file_hub_reading_locked(int slot_index, helix::ams::Observation& hub);

    /// Repaint @p slot from its lane and stamp the seated slot LOADED again.
    /// Caller holds mutex_.
    void paint_slot_from_lane_locked(int slot_index, SlotInfo& slot);

    /// File @p slot_index's kept reading again beside the record overrides_ now
    /// holds, for a record that came, changed or went between two hub frames.
    /// Nothing on ACEPRO, whose reading outranks the record, nor without a kept
    /// reading. Caller holds mutex_.
    void refile_hub_reading_locked(int slot_index);

    /// Put an edit that went through onto the live slot, marking its
    /// temperatures the user's when it moved them. Takes mutex_.
    void apply_edit_to_slot(int slot_index, const SlotInfo& info);

    /// The ACE_SET_SLOT command writing @p info to @p slot_index's ACEPRO
    /// inventory entry (EMPTY=1 for an edit naming no material and no colour),
    /// or "" when the edit lacks the material or nozzle temperature the
    /// command requires, or names a material IMoonrakerAPI::is_safe_material_param()
    /// refuses. Takes mutex_ (slot_command()); call without it.
    [[nodiscard]] std::string set_slot_gcode(int slot_index, const SlotInfo& info) const;

    /// Lay the hub's temperatures (temp_min / temp_max, or the ACEPRO
    /// driver's single `temp`) onto @p slot, unless a user edit moved the
    /// slot's temperatures this session. Caller holds mutex_.
    void apply_hub_temps_locked(int slot_index, SlotInfo& slot,
                                const helix::ace::SlotDelta& entry) const;

    /// Clear user_temps_ for @p slot_index. Caller holds mutex_.
    void forget_user_temps_locked(int slot_index);

    /// Per bay, whether a user edit this session set the temperatures; cleared
    /// with the override and at on_started(). Under mutex_.
    std::vector<bool> user_temps_;

    /// Per bay, the last identified tag read. Under mutex_.
    std::vector<std::optional<helix::ams::TagReading>> tag_readings_;

    // REST Fallback (for BunnyACE/DuckACE without get_status())

    void start_rest_fallback();
    void stop_rest_fallback();
    void rest_polling_loop();

    void poll_info();
    void poll_status();
    void poll_slots();

    /// What a poll does with an answered /status or /slots result, and what
    /// the plugin's pushed result gets: parse it and announce a change.
    /// Main thread.
    void apply_rest_status(const nlohmann::json& result);
    void apply_rest_slots(const nlohmann::json& result);

    /// What a poll does with a /status read that returned no data, and what
    /// a pushed error answer gets: count it, and surface a bridge that never
    /// answered. Main thread.
    void note_rest_status_failure(const std::string& error);

    /// Whether the REST thread polls /status and /slots on this pass: every
    /// pass while polling, every kIdlePollInterval once @p idle, and every
    /// kVendorPushBackstop while the plugin pushes.
    static bool rest_data_poll_due(bool pushing, std::chrono::steady_clock::duration since_last,
                                   bool idle = false);

    /// Publish to the REST thread whether anything is under way that needs the
    /// full poll rate: an operation, a drying run, an insert waiting on its tag
    /// read (counted in parse passes) or a print. Main thread; takes mutex_, which
    /// the REST thread must not, since on_stopping() joins it with mutex_ held.
    void refresh_rest_busy();

    /// The bridge's /status and /slots answers pushed by the HelixPrint
    /// plugin. Main thread.
    void on_vendor_state(const nlohmann::json& payload);

    /// Fold the plugin's current answer into vendor_push_, polling the bridge
    /// once when that owes a read. Main thread.
    void refresh_vendor_push();

    /**
     * @brief Pick the ace/filament_hub/ace_instance_N object to parse from a
     *        status frame, by one preference order.
     *
     * Both selection passes share this so the key list cannot drift between
     * them. The predicate varies by caller: with @p require_slots the object
     * must carry a non-empty "slots" array — the on_started() query commits to
     * the WebSocket subscription path only on real slot data, so a manager-only
     * object (the ACEPRO driver's `ace` exposes `ace_instances`/`current_index`
     * but NO `slots`; the per-unit data lives in `ace_instance_N`) falls
     * through to the REST bridge at /server/ace/ instead of parsing zero slots
     * off the manager (#1069). Without it, any non-empty object qualifies —
     * notify frames carry only CHANGED fields, so a legitimate delta (e.g. a
     * native `filament_hub` restating `current_filament`) has no slots array;
     * @p skip excludes an object the caller parses separately (the manager).
     *
     * @param status The `result.status` object from printer.objects.query, or
     *        one notify_status_update frame's status object
     * @param matched_key Out: set to the picked key ("filament_hub"/"ace"/
     *        "ace_instance_N") when an object matches; left unchanged
     *        otherwise. May be null. Owned std::string so the key stays valid
     *        regardless of the source json's lifetime (the `ace_instance_N`
     *        keys are dynamic, not string literals).
     * @param require_slots Require a non-empty "slots" array on the pick
     * @param skip Never pick this object (pointer into @p status; may be null)
     * @return Pointer to the picked object (borrowed from @p status), or
     *         nullptr when nothing matches
     */
    static const nlohmann::json* select_ace_object(const nlohmann::json& status,
                                                   std::string* matched_key,
                                                   bool require_slots = true,
                                                   const nlohmann::json* skip = nullptr);

    /**
     * @brief The lowest-numbered `ace_instance_N` object whose value satisfies
     *        @p predicate. The ACEPRO driver's instance objects carry the slot
     *        data (#1107). Walks ace_instance_objects, so the same instances in
     *        the same order.
     *
     * @param status A query result.status object or one notify frame's status
     * @param predicate Object filter; defaults to any instance object.
     *        Borrowed by select_ace_object with its own mode-specific filter.
     * @return The instance number and its object (borrowed from @p status),
     *         or nullopt
     */
    static std::optional<std::pair<int, const nlohmann::json*>> lowest_ace_instance(
        const nlohmann::json& status, const std::function<bool(const nlohmann::json&)>& predicate =
                                          [](const nlohmann::json&) { return true; });

    /**
     * @brief The manager-shaped `ace` object in a status frame, when one is
     *        present.
     *
     * The ACEPRO driver splits its surface: each unit's slots live on
     * `ace_instance_N`, while the top-level `ace` is a manager whose only
     * seat signal is `current_index` (#1069). A slot-bearing `ace` (ValgACE)
     * is NOT a manager — returning null for it keeps the caller from parsing
     * the same object twice. Any other non-empty `ace` is one: its notify
     * deltas omit `current_index` whenever the seat did not change.
     *
     * @param status A printer.objects.query result.status object, or one
     *        notify_status_update frame's status object
     * @return Pointer to the manager object (borrowed from @p status), or
     *         null when no manager-shaped `ace` is present
     */
    static const nlohmann::json* manager_ace_object(const nlohmann::json& status);

    /// `<verb> INSTANCE=<instance> INDEX=<unit-local slot>` for global slot
    /// @p slot, or `<verb> INDEX=<slot>` on a driver that names no unit.
    /// Takes mutex_.
    std::string slot_command(const std::string& verb, int slot) const;

    /// Whether commands may be sent to unit @p unit: it exists and is no gap in
    /// the instance chain. Caller holds mutex_.
    [[nodiscard]] bool unit_addressable_locked(int unit) const;

    /// The ` INSTANCE=<n>` argument a dryer command for unit @p unit carries
    /// (empty when the driver names no unit), or nullopt when no unit answers
    /// to it. Takes mutex_.
    [[nodiscard]] std::optional<std::string> dryer_instance_argument(int unit) const;

    /// The `ace_instance_N` key for instance @p n.
    static std::string ace_instance_key(int n);

    /// Every `ace_instance_N` member of @p status that is a non-empty object
    /// numbered within [0, kMaxUnits), sorted by N.
    static std::vector<std::pair<int, const nlohmann::json*>>
    ace_instance_objects(const nlohmann::json& status);

    /// Parse every instance object of a frame, ascending, then @p primary (a
    /// slot-bearing object that is no instance) and the manager object when
    /// there are any, so slots land before the seat stamps onto them.
    /// @return the number of the highest instance parsed plus one (0 for none)
    int parse_instances_then_manager(
        const std::vector<std::pair<int, const nlohmann::json*>>& instances,
        const nlohmann::json* primary, const nlohmann::json* manager);

    /// Publish the manager's `rdm_sensor` / `toolhead_sensor` readings on every
    /// unit: all units feed the one hub.
    void apply_path_sensors_locked(const helix::ace::PathSensors& sensors);

    /// Give @p unit the hub and toolhead sensor readings in hand. Caller holds mutex_.
    void stamp_path_sensors_locked(AmsUnit& unit) const;

    /// Apply one slot's delta (status, colour, material, tool, tag evidence, lane
    /// layering) to @p slot, a live slot already numbered by index_units_locked().
    /// @return true when the slot's tool number changed. Caller holds mutex_.
    bool apply_slot_delta_locked(SlotInfo& slot, const helix::ace::SlotDelta& entry);

    /// Publish every slot's mapped_tool as the tool map, in both directions, so
    /// T badges show only where tool and spool numbers part; with no slot
    /// naming a tool the map is empty. Caller holds mutex_.
    void publish_tool_map_locked();

    /// Unit @p unit (negative reads as 0), creating the units up to it. A unit
    /// created only to hold the places before a higher one is not connected and
    /// holds kSlotsPerUnit placeholder slots, so later units keep their global
    /// numbers when it reports. Caller holds mutex_.
    AmsUnit& unit_locked(int unit);

    /// Renumber every unit's slots in order (first index, count, local and
    /// global index) and the system's total.
    /// @return true when a unit that already had slots moved. Caller holds mutex_.
    bool index_units_locked();

    /// Publish a unit's own status word and resolve the system's action from
    /// every unit's. Caller holds mutex_.
    void set_unit_action_locked(int unit, AmsAction action);

    /// The global slot carrying the driver's tool number @p tool (-1 for none);
    /// drivers that publish no tool numbers number tools by slot.
    /// Caller holds mutex_.
    [[nodiscard]] int slot_for_tool_locked(int tool) const;

    /// The tool the driver numbers global slot @p slot_index as, or -1 when it
    /// has named none and cannot be guessed. Caller holds mutex_.
    [[nodiscard]] int tool_for_slot_locked(int slot_index) const;

    /// Seat the manager's `current_index` tool: the tool is stated even when
    /// its unit has not reported yet, so current_slot is then -1.
    /// @return true when current_tool, seat_loaded_ or current_slot changed
    bool seat_from_tool_locked(int tool);

    /// Drop every unit at or past @p count, with its dryer, status word and
    /// link: the bootstrap answer names every unit there is, so one it does
    /// not name is gone (a restart onto fewer units, or onto another driver).
    /// Locks mutex_.
    void keep_units(size_t count);

    /// The ACEPRO instance number unit @p unit is: the unit index itself when
    /// each `ace_instance_N` is its own unit, and on the REST bridge (which
    /// serves one unit) the instance its /status reported serving. Caller
    /// holds mutex_.
    [[nodiscard]] int ace_instance_for_unit_locked(int unit) const;

    /// Apply what each unit says about itself (unit_states_) to the
    /// units: its model as the unit's name, its firmware, and on the ACEPRO
    /// driver a display name, the short product name for its protocol,
    /// numbering the second and later unit of one name. Caller holds mutex_.
    void apply_unit_identities_locked();

    /// Apply the identity-independent half of a frame's slot array to unit
    /// @p unit_index (see apply_ace_object_locked).
    void apply_unit_slots_locked(const helix::ace::ObjectDelta& d, int unit_index);

    /// End a load or unload this backend sent, at its ack or error: a
    /// LOADING or UNLOADING reads IDLE, anything else (an ERROR a unit
    /// reported while it ran) is left standing. Caller holds mutex_.
    void end_own_op_locked();

    /// The error answer to a load or unload: ends it, but a timeout only once
    /// Klipper has finished the script.
    [[nodiscard]] helix::SharedCallback<void(const MoonrakerError&)> own_op_unanswered();

    /// Track the ACEPRO manager's `target_index` (the global tool a toolchange
    /// is heading for, -1 when none is under way). While it names a tool
    /// that is not seated, the target is the pending slot and an idle hub
    /// reads as LOADING, so a toolchange the printer started itself (PRINT_START,
    /// a T<n> mid-print, a macro) shows on the path before the tool seats.
    /// Swapping out a seated tool reads as UNLOADING until the hub sensor
    /// clears, so the path stays on the outgoing lane while it retracts.
    /// A failed toolchange leaves the target set for RESUME to retry; nothing
    /// moves then, so it shows as neither busy nor pending.
    /// Caller holds mutex_; parse the path sensors first.
    /// @return true when pending_target_slot or action changed
    bool apply_target_index_locked(std::optional<int> target_index,
                                   std::optional<bool> toolchange_in_progress);

    /// The driver is working toward target_index_, not only remembering it.
    [[nodiscard]] bool driver_changes_tool_locked() const;

    /// @return true when current_slot/current_tool/filament_loaded changed
    bool seat_from_local_index_locked(int slot_index);

    // Per-unit state

    /// What the backend keeps for each ACE unit, by unit index. Kept apart from
    /// AmsUnit: a notify frame can name a unit before its slots arrive, and a
    /// later frame restates only the fields that changed. Guarded by mutex_.
    struct UnitState {
        DryerInfo dryer = helix::ace::ace_pro_dryer_info();
        AmsAction action = AmsAction::IDLE; ///< The unit's own status word
        /// The unit's connection state; nullopt until a frame states one.
        std::optional<bool> link;
        /// The unit-local slot its driver is feed-assisting (-1 for none);
        /// nullopt until the unit has said.
        std::optional<int> feed_assist_slot;
        // Identity: what the unit says about itself.
        std::string model;     ///< `model`, e.g. "Anycubic Color Engine Pro"
        std::string protocol;  ///< `protocol`: "ace1_json" (ACE Pro) or "ace2_proto" (ACE 2)
        std::string firmware;  ///< `firmware`
        bool reported = false; ///< The driver has published this instance

        /// Drop what the previous session stated; the dryer reading stays until
        /// a frame restates it.
        void forget_session() {
            action = AmsAction::IDLE;
            link.reset();
            feed_assist_slot.reset();
            model.clear();
            protocol.clear();
            firmware.clear();
            reported = false;
        }
    };
    std::vector<UnitState> unit_states_;

    /// The state of unit @p unit (negative reads as 0), growing unit_states_
    /// to hold it. Caller holds mutex_.
    UnitState& unit_state_locked(int unit);

    /// Unit @p unit's dryer, grown with the ACE Pro defaults. Caller holds mutex_.
    DryerInfo& dryer_locked(int unit);

    /// The Feed Assist toggle for the loaded slot: on when its unit assists that
    /// slot, without a value until the unit has said, and disabled with nothing
    /// loaded.
    [[nodiscard]] helix::printer::DeviceAction feed_assist_action_locked() const;

    std::vector<std::string> discovered_instances_;

    // Where the lane records live
    //
    // The ACEPRO driver's lane sync (on by default) replaces every lane_data
    // record at each Klipper start, print end and inventory change, and deletes
    // the lanes it does not know, the external spool's among them. While it is on,
    // HelixScreen's records live in kOverrideNamespace; otherwise in lane_data.
    // No store is open until the driver's config has answered and the records
    // are where it says (bring_lane_records()). Main thread.

    void configure_lane_record_store_locked(helix::ams::FilamentSlotOverrideStore& store) override;
    [[nodiscard]] static helix::ams::ExtrasFields private_extras_fields();
    /// Read the driver's config, then keep_lane_records_in() what it says. Asked
    /// again every kLaneSyncRetryMs until Klipper answers.
    void ask_lane_sync();
    /// Open the store on @p ns once the records are there; nothing when it is
    /// open on it already.
    void keep_lane_records_in(const std::string& ns);
    void retry_lane_sync();
    /// Add our records in lane_data to records_before_restart_. Taken as Klipper
    /// leaves ready, before the driver's next start, and again at each ask.
    void remember_own_records_locked();
    static constexpr uint32_t kLaneSyncRetryMs = 10000;
    /// The latest ask; an answer to an earlier one is dropped.
    uint64_t lane_sync_ask_ = 0;
    bool lane_records_homeless_ = false;
    /// One move at a time: a second would read the home key the first is about
    /// to change.
    bool lane_move_out_ = false;
    /// lane_data's records of ours as they stood before Klipper restarted: the
    /// driver writes over them as soon as its sync comes on. Empty once the
    /// config has said where the records live.
    std::unordered_map<int, helix::ams::LaneDataRecord> records_before_restart_;

    /// Which driver surface is talking, from the weakest claim to the strongest.
    /// Raised by what a frame or answer shows, reset by on_started().
    enum class Surface {
        SingleObject, ///< One `ace` / `filament_hub` object, or the plain REST bridge: one unit
        AceProBridge, ///< ACEPRO driver seen (`ace_manager`, or instance objects) while its
                      ///< slots arrive over the REST bridge: still one unit, INSTANCE= commands
        AceProObjects ///< ACEPRO driver whose `ace_instance_N` objects carry the slots:
                      ///< every instance is its own unit
    };
    Surface surface_ = Surface::SingleObject;

    /// Slot and dryer commands carry INSTANCE= (the ACEPRO driver acts on every
    /// unit it has when none is named).
    [[nodiscard]] bool names_unit_in_commands() const {
        return surface_ != Surface::SingleObject;
    }
    /// Each `ace_instance_N` object is unit N of the system.
    [[nodiscard]] bool shows_each_instance_as_unit() const {
        return surface_ == Surface::AceProObjects;
    }
    /// Move surface_ up to @p seen; a weaker claim never lowers it.
    void raise_surface_locked(Surface seen) {
        surface_ = std::max(surface_, seen);
    }

    // Discovery listed native GoKlipper's `filament_hub`, which registers no
    // ACE_RESET or ACE_RECOVER. Guarded by mutex_.
    bool native_hub_ = false;

    // Info tracking
    std::atomic<bool> info_fetched_{false};
    std::atomic<int> info_fetch_failures_{0};

    // Data-endpoint (/status + /slots) tracking. /server/ace/info is optional —
    // model/slots come from /status + /slots — so the "bridge not found" error
    // is gated on the DATA endpoints failing, not on /info (#1069). rest_data_ok_
    // latches true once /status or /slots ever succeeds; data_fetch_failures_
    // counts consecutive /status failures (reset by any /status OR /slots
    // success) and drives the one-shot error toast only while rest_data_ok_ is
    // still false.
    std::atomic<bool> rest_data_ok_{false};
    std::atomic<int> data_fetch_failures_{0};

    // The ACEPRO instance the REST bridge's /status serves (`instance_index`):
    // without ?instance= the bridge picks it from current_index, so it is read
    // back rather than assumed. Guarded by mutex_.
    int rest_instance_ = 0;

    /// Guards ACE's own RPC and REST callbacks. Separate from the base
    /// lifetime_ because on_stopping() expires these without
    /// expiring the status subscription.
    helix::AsyncLifetimeGuard op_lifetime_;

    // REST fallback state
    bool use_rest_fallback_{false};
    // The HelixPrint plugin pushes the bridge's answers while its feature is
    // ready; the REST loop skips its data polls for as long as it does.
    helix::VendorStateTracker vendor_push_;
    static constexpr const char* kVendorPushFeature = "vendor_ace";
    static constexpr const char* kVendorPushVendor = "ace";
    static constexpr int kVendorPushMinVersion = 1;
    /// Passes on which the REST thread polled /status and /slots.
    std::atomic<int> rest_data_polls_{0};
    std::thread rest_polling_thread_;
    std::atomic<bool> rest_stop_requested_{false};
    /// refresh_rest_busy()'s last answer.
    std::atomic<bool> rest_busy_{false};
    /// A command went out or an answer brought a change; the REST thread takes it.
    std::atomic<bool> rest_activity_{false};
    std::condition_variable rest_stop_cv_;
    std::mutex rest_stop_mutex_;

    // Configuration
    static constexpr int kPollIntervalMs = 500;
    /// Data poll period with nothing under way. A spool put in, or a change started from
    /// another screen, waits at most this long, and its answer restores the full rate.
    static constexpr std::chrono::seconds kIdlePollInterval{2};
    /// How long the full rate outlasts the last activity, a start included.
    static constexpr std::chrono::seconds kPollSettleWindow{10};
    /// Consecutive data-endpoint (/status) failures before surfacing the
    /// "Moonraker bridge not found" error (genuinely-missing-bridge case).
    static constexpr int kMaxDataFetchFailures = 3;
    static constexpr int kSlotsPerUnit = helix::ace::kSlotsPerUnit;
    static constexpr int kMaxUnits = helix::ace::kMaxUnits;

    // Layer any configured FilamentSlotOverride for `slot_index` over `slot`,
    // mutating `slot` in place. Override wins for every non-default field;
    // default values (empty string, 0, -1.0 weights) fall through to the
    // firmware-reported data untouched. Called from parse_ace_object so every
    // parse path picks up the override before the SlotInfo is exposed via
    // events. ACE hardware doesn't carry brand/spool/weights, so the override
    // is the only source for those fields; color/material come from both the
    // firmware and user edits and the override wins per the merge policy.

    // Insert-edge verdict (prestonbrown/helixscreen#1710). The status
    // transition EMPTY -> present (AVAILABLE / LOADED) is "a spool was put
    // in"; what that insert does to the stored override is the insert rule's
    // call on the two tag readings: DifferentSpool clears the override (via
    // clear_override_locked, so stale brand/spool_name/spoolman_id from the
    // previous spool don't bleed onto the new one), SameSpool keeps it, and
    // NoEvidence keeps it and offers the same-spool notice on the UI thread.
    //
    // The frame that reports the spool can precede the one carrying its tag
    // read, so an insert edge whose frame carries no read does not judge: it
    // arms pending_insert_reads_, the first rfid-bearing frame for the bay
    // judges it, and a read that never lands expires to the no-evidence
    // notice after kAcePendingReadParsePasses parse passes. A bay that
    // empties with an insert still pending drops it.
    //
    // Called from parse_ace_object BEFORE apply_resolved_lane, so the check
    // decides based on parsed firmware status (not the resolved view). The
    // caller is responsible for skipping the very first observation (no prior
    // prev_slot_status_ entry) - first-observation is a baseline and never
    // fires.
    void check_hardware_event_clear(SlotInfo& slot, int slot_index, SlotStatus previous_status,
                                    SlotStatus current_status,
                                    const helix::ams::SpoolEvidence& inserted);

    /// Classify one insert against the reading the bay's previous occupant
    /// left in last_spool_evidence_ and act on the verdict:
    /// DifferentSpool clears the override, NoEvidence offers the same-spool
    /// notice, SameSpool keeps everything. Caller holds mutex_.
    void judge_insert_locked(SlotInfo& slot, int slot_index,
                             const helix::ams::SpoolEvidence& inserted);
    /// @return whether the record was cleared
    bool judge_insert_locked(SlotInfo& slot, int slot_index,
                             const std::optional<helix::ams::SpoolEvidence>& before,
                             const helix::ams::SpoolEvidence& inserted);

    /// Inserts decided while no lane record was open to act on: what the bay
    /// held before the first and what the last one read. Judged after the
    /// records are read. Guarded by mutex_.
    std::unordered_map<
        int, std::pair<std::optional<helix::ams::SpoolEvidence>, helix::ams::SpoolEvidence>>
        unjudged_inserts_;
    void judge_waiting_inserts();

    // The record's `fingerprint` is the material the hub stated for the spool it
    // describes. Another material from the hub (an ACE_SET_SLOT of someone
    // else's, a swap while HelixScreen was off) makes the record doubtful, and
    // the user is asked. A color alone, a placeholder, an empty bay and another
    // spelling of one material say nothing; the first material a record without
    // one meets is taken as its own.

    /// Compare every hub reading with its record, after each read of the
    /// records. Main thread, mutex_ not held; so are the two below it.
    void compare_hub_materials();
    /// Offer the same-spool notice. With a material the hub already describes
    /// the new spool, so Clear drops our record alone, and the material becomes
    /// the record's only once the user closes the notice; until then every
    /// comparison asks and the notice's quiet time spaces the questions.
    /// Without one (an insert) Clear clears the hub's values too.
    void ask_same_spool(int slot_index, const std::string& material);
    /// The user closed that notice: the record stands, and @p material is its own.
    void confirm_slot_record(int slot_index, const std::string& material);
    void save_hub_material(int slot_index, const std::string& material);
    /// The material each slot's record was last given without the user. A
    /// refused write reads the records again, so repeating it would never end.
    /// Main thread.
    std::unordered_map<int, std::string> hub_material_saved_;
    /// ACE_SET_SLOT makes ACEPRO read a tagged spool again, and the tag's
    /// material then replaces the one just set: the material of the tag each
    /// slot was edited over, until the bay empties. Guarded by mutex_.
    std::unordered_map<int, std::string> edited_over_tag_;
    [[nodiscard]] bool tag_put_back_locked(int slot_index, const std::string& material) const;
    /// The user is saving the slot. An edit that @p names_spool (its material
    /// or spool link) takes the hub's present material with it; any other only
    /// fills in a material the record does not have.
    void describe_hub_material_locked(int slot_index, bool names_spool);
    /// A record HelixScreen signed that says something about the slot's spool.
    /// Another client's is not ours to write a material into.
    [[nodiscard]] bool own_record_locked(int slot_index) const;

    /// The live slot at global index @p slot_index on whichever unit holds it,
    /// or nullptr. Caller holds mutex_.
    SlotInfo* mutable_slot_locked(int slot_index);
    SlotInfo* identity_slot_locked(int slot_index) override;
    [[nodiscard]] const SlotInfo* slot_info_locked(int slot_index) const override {
        return const_cast<AmsBackendAce*>(this)->mutable_slot_locked(slot_index);
    }

    /// Undo the derived LOADED stamp, restoring the status the last parse
    /// wrote. Caller holds mutex_. Runs at the TOP of every parse so
    /// check_hardware_event_clear, prev_slot_status_ and
    /// parse_slots_response's `status != slot.status` change detection all see
    /// firmware truth — without it, /slots would report a change on every
    /// 500 ms poll forever.
    void clear_seated_slot_stamp_locked();

    /// Re-derive the LOADED stamp from the arbitrated aggregate and apply it.
    /// Caller holds mutex_. Runs at the BOTTOM of every parse, and after the
    /// optimistic aggregate writes in load_filament()/unload_filament().
    ///
    /// Deliberately keyed on the aggregate rather than on the per-slot status
    /// string. Native GoKlipper's per-slot vocabulary
    /// (empty/ready/preload/running/runout) has no seated state at all — it
    /// answers that with the separate top-level `current_filament` — and
    /// community ValgACE's "loaded" sits in the same enumeration as
    /// "available"/"ready", the same slot-local trap as AFC's lane status
    /// "Loaded" meaning loaded-to-hub. slot_status_from_string() therefore
    /// stays as it is; the seated slot is whichever one parse_ace_object /
    /// parse_status_response arbitrated to, and a HUB backend has exactly one.
    ///
    /// Also publishes system_info_.filament_loaded from seat_loaded_, so the
    /// seat and the stamp cannot disagree. Returns whether that flag changed.
    bool apply_seated_slot_stamp_locked();

    /// The seat reaches the nozzle: what the path draws, not what the driver names.
    [[nodiscard]] bool seat_at_nozzle_locked() const;

    /// The driver names a seated tool, idle, but both path sensors read clear.
    [[nodiscard]] bool path_empty_under_seat_locked() const;

    /// The tool the driver states is seated, before the path sensors are
    /// weighed. system_info_.filament_loaded is the published answer, derived
    /// from this by apply_seated_slot_stamp_locked().
    bool seat_loaded_ = false;

    /// Slot index the LOADED stamp currently sits on, and the status the parse
    /// had written there before it was overwritten. -1 / UNKNOWN when no stamp
    /// is outstanding.
    int seated_stamp_slot_ = -1;
    SlotStatus seated_stamp_prev_ = SlotStatus::UNKNOWN;

    /// Set once a manager object has stated `current_index` (object path or the
    /// REST bridge's `ace_manager`). That driver owns the seat, so a G-code ack
    /// must not stamp one: it answers a toolchange it will not perform with a
    /// plain respond_info and no error, and `current_index` then stays at -1 —
    /// unchanged, so Klipper sends no frame to contradict the stamp
    /// (prestonbrown/helixscreen#1676).
    bool manager_states_seat_ = false;

    /// Last `target_index` the manager stated (-1 = no toolchange under way),
    /// whether the LOADING/UNLOADING currently shown was raised from it rather
    /// than by this backend's own load command, and whether the outgoing
    /// strand has cleared the hub during this toolchange. The hub sensor is
    /// made again once the incoming strand arrives, so only the latch tells
    /// the two phases apart.
    int target_index_ = -1;
    bool driver_action_ = false;
    /// The manager's `toolchange_in_progress`; unset on a driver without it.
    std::optional<bool> toolchange_in_progress_;
    // The load (LOADING) or unload (UNLOADING) this backend sent and still
    // owns, IDLE when none: its action ends with the command's ack, not when a
    // unit reads ready or the driver's target clears. Guarded by mutex_.
    AmsAction own_op_ = AmsAction::IDLE;
    bool swap_hub_cleared_ = false;

    /// Whether the driver has published `ace_pro_enabled`, and its last value.
    /// Absent means this rig has no master switch at all, which is a different
    /// answer from "has one, currently on".
    bool ace_pro_enabled_seen_ = false;
    bool ace_pro_enabled_ = true;

    [[nodiscard]] helix::printer::EndlessSpoolConfig endless_spool_config_locked() const;

    /// Slots whose raw driver status is exactly "ready": the only swap targets
    /// the driver's endless spool considers (our SlotStatus folds preload,
    /// running, loaded and available into the same value).
    std::set<int> driver_ready_slots_;
    void note_driver_ready_locked(int global_index, const std::string& driver_status);

    /// The driver's endless-spool switch and match mode ("exact" | "material" |
    /// "next"), from the manager object. Unseen means the driver predates it.
    bool endless_spool_seen_ = false;
    bool endless_spool_on_ = false;
    std::string endless_spool_mode_ = "exact";

    /// Macros that turn the ACE path off (engaging bypass) and back on.
    std::string bypass_on_macro_;
    std::string bypass_off_macro_;

    /// What discovery found for the pair, and the macros the user may pick
    /// instead (kAutoMacro first). Re-resolved when a pick changes.
    helix::BypassMacros bypass_detected_;
    std::vector<std::string> bypass_macro_options_;

    using ParkState = helix::ace::ParkState;

    /// Records slot `index`'s park_state. Returns whether it changed.
    bool note_park_state_locked(int index, ParkState state);

    /// An idle slot the driver parked draws staged at the hub: not the seated
    /// slot, no toolchange or load under way, filament present.
    [[nodiscard]] bool slot_parked_at_hub_locked(int slot_index) const;

    std::map<int, ParkState> park_states_;

    /// The hub's last reading per slot, as stated: the lane's Firmware source
    /// lacks what a record outranks. Dropped with the session and with the
    /// slot's unit.
    std::map<int, helix::ams::Observation> hub_readings_;

    /// The two path sensors, when the driver publishes them. An unloaded strand
    /// parks just short of the hub rather than back at the spool, so these are
    /// what say where filament actually sits between slot and nozzle
    /// (prestonbrown/helixscreen#1678). A hub reporting neither leaves the path
    /// answering from the seat alone.
    bool path_sensors_seen_ = false;
    bool rdm_sensor_ = false;
    bool toolhead_sensor_ = false;

    // Previous slot status per slot index. Used as the insert-edge signal:
    // an EMPTY -> present transition runs the insert rule. Map presence also
    // acts as the baseline guard: absent entry means "no prior observation"
    // and the check is skipped (first observation never clears). Access is
    // always under mutex_ (parse_ace_object is the only writer/reader);
    // cleared in on_started() so a reconnect re-baselines.
    std::unordered_map<int, SlotStatus> prev_slot_status_;

    // What the hub's tag reader last got off the spool occupying each bay.
    // Written only by frames that carry a read (rfid true), and deliberately
    // NOT cleared when the bay empties: the reading of the spool that left is
    // the comparison side of the insert rule when the next one arrives, and a
    // no-read frame stating hub memory must not overwrite it. All access
    // under mutex_ (parse_ace_object); cleared in on_started() so a
    // reconnect re-baselines.
    std::unordered_map<int, helix::ams::SpoolEvidence> last_spool_evidence_;

    // Inserts whose tag read had not landed when the bay reported the spool:
    // slot index -> parse passes since the arm. Armed by
    // check_hardware_event_clear on the EMPTY -> present edge of a frame
    // carrying no read; judged and erased on the first rfid-bearing frame for
    // the bay; erased when the bay empties or when the read expires. All
    // access under mutex_ (parse_ace_object).
    std::unordered_map<int, int> pending_insert_reads_;
};

} // namespace helix

#endif // HELIX_HAS_ACE

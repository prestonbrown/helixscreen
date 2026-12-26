// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#if HELIX_HAS_ACE

#include "ace_slot_parse.h"
#include "ace_status_parse.h"
#include "ams_bypass_policy.h"
#include "ams_engine_backend.h"
#include "ams_loaded_lane_key.h"
#include "async_lifetime_guard.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_binding.h"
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
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace helix {

class AceTestAccess;

/// Anycubic ACE units under any of their Klipper drivers: native GoKlipper (`filament_hub`),
/// ValgACE and its forks (`ace`), and the ACEPRO driver (a manager `ace` beside one
/// `ace_instance_N` per unit).
///
/// State arrives in Klipper status frames. A driver whose objects carry no slots is read
/// through its Moonraker bridge instead, polled at /server/ace/. Which driver states what, and
/// the commands: docs/devel/FILAMENT_BACKEND_ACE.md.
class AmsBackendAce : public AmsEngineBackend, public helix::ILoadedLaneKey {
  public:
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::IDryer>()) {
            return static_cast<helix::IDryer*>(&dryer_);
        }
        if (tag == helix::type_tag<helix::ILoadedLaneKey>()) {
            return static_cast<helix::ILoadedLaneKey*>(this);
        }
        return AmsEngineBackend::capability(tag);
    }

    /// The tool number, which the ace status names as `current_index`.
    [[nodiscard]] std::string loaded_lane_key(int /*slot*/, int tool) const override {
        return tool >= 0 ? std::to_string(tool) : std::string();
    }

    AmsBackendAce(IMoonrakerAPI* api, helix::IMoonrakerClient* client);
    ~AmsBackendAce() override;

    /// Every ACE object discovery found, as a `printer.objects.subscribe` objects map, or `ace`
    /// when it recorded none. Empty unless @p hw detected ACE.
    [[nodiscard]] static nlohmann::json required_status_objects(const helix::PrinterDiscovery& hw);

    [[nodiscard]] AmsType get_type() const override {
        return AmsType::ACE;
    }
    /// ACE_CHANGE_TOOL TOOL=n is not a command GcodeToolRemapper rewrites.
    [[nodiscard]] RemapStrategy get_remap_strategy() const override {
        return RemapStrategy::None;
    }

    [[nodiscard]] PathTopology get_topology() const override {
        return PathTopology::HUB;
    }
    [[nodiscard]] PathSegment get_filament_segment() const override;
    [[nodiscard]] PathSegment get_slot_filament_segment(int slot_index) const override;
    [[nodiscard]] PathSegment infer_error_segment() const override;

    /// Constant capability answers; see BackendTraits.
    static constexpr BackendTraits kTraits = [] {
        BackendTraits t;
        t.has_per_slot_loaded_authority = true; // apply_seated_slot_stamp_locked()
        t.has_environment_sensors = true;
        // There is no "select without loading": Select loads the slot.
        t.select_slot_moves_toolhead = true;
        return t;
    }();
    [[nodiscard]] BackendTraits traits() const override {
        return kTraits;
    }

    /// Also forgets the toolchange the driver last stated, so the next frame cannot raise the
    /// one the restart ended.
    void on_klipper_restarted() override;
    /// Asks again who writes lane_data: the config is read anew at every start.
    void on_klippy_ready() override;
    void on_klippy_not_ready() override;

    /// The namespace HelixScreen keeps its lane records in while the ACEPRO
    /// driver writes lane_data. Listed in private_lane_record_namespaces().
    static constexpr const char* kOverrideNamespace = "helix-screen-ace-overrides";
    /// Also false until the driver's config says where the records live.
    [[nodiscard]] bool lane_records_ready() const override {
        return !lane_records_homeless_ && AmsEngineBackend::lane_records_ready();
    }
    /// Without the ACEPRO driver no edit reaches the hub, so the lane record
    /// is a lane's only identity.
    [[nodiscard]] bool lane_record_is_only_identity() const override;

    /// A bay's last identified tag read. Dropped when the bay empties or a finished read finds
    /// no tag.
    [[nodiscard]] std::optional<helix::ams::TagReading> tag_reading(int slot_index) const override;

    /// Keeps the seated slot's LOADED mark over the repaint. On ACEPRO, material, color and
    /// nozzle temperature stay as shown until the hub states them again.
    void repaint_slot_from_lane(int slot_index) override;

    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;
    /// Empty: nothing here can re-aim a tool.
    [[nodiscard]] std::vector<int> get_tool_mapping() const override {
        return {};
    }
    /// T<n> loads slot_for_tool_locked(n).
    [[nodiscard]] helix::FirmwareRouting firmware_default_routing() const override;

    /// Bypass is the driver's `ace_pro_enabled` switch turned off: a spool fed by hand while
    /// the whole ACE path is disabled. Publishing the switch is the capability. Only the rig's
    /// own macros throw it, because they check for a loaded tool and a running print first, so
    /// a rig without them has no bypass.
    [[nodiscard]] bool is_bypass_active() const override;
    void set_bypass_macros(helix::BypassMacros macros);
    /// The bypass macros and the driver's objects, from discovery.
    void set_discovery(const helix::PrinterDiscovery& discovery) override;

    [[nodiscard]] std::vector<helix::printer::DeviceSection> get_device_sections() const override;
    [[nodiscard]] std::vector<helix::printer::DeviceAction> get_device_actions() const override;
    AmsError do_execute_device_action(const std::string& action_id, const std::any& value) override;

    /// Read-only, once the driver has published `endless_spool_enabled`: it derives its swap
    /// target from the match mode and the inventory, so no slot has a backup to write.
    [[nodiscard]] helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const override;
    /// The groups the match mode makes of the ready slots.
    [[nodiscard]] helix::printer::EndlessSpoolConfig get_endless_spool_config() const override;

  protected:
    [[nodiscard]] AmsError plan_job_locked(const JobRequest& want, JobPlan& plan) const override;
    /// Seats the slot a finished load or unload leaves, where the driver never states the seat.
    void on_job_ended_locked(JobKind kind, const JobPlan& plan, JobOutcome outcome) override;
    [[nodiscard]] helix::ams::EditPlan plan_edit_locked(int slot_index, const SlotInfo& before,
                                                        const SlotInfo& edited) const override;
    [[nodiscard]] std::function<void()>
    on_edit_started_locked(int slot_index, const SlotInfo& before, const SlotInfo& edited) override;
    /// ACEPRO keeps one temperature per slot, and takes it from the edit.
    [[nodiscard]] bool firmware_holds_nozzle_temp_locked() const override {
        return names_unit_in_commands();
    }

    [[nodiscard]] const DryerInfo* dryer_locked(int unit) const override;
    [[nodiscard]] AmsError dryer_start_gcode_locked(const DryingRequest& request,
                                                    std::string& gcode) const override;
    [[nodiscard]] AmsError dryer_stop_gcode_locked(int unit, std::string& gcode) const override;

    AmsError apply_endless_spool_enabled(bool enabled) override;

    void handle_status(const nlohmann::json& status) override;
    void on_started() override;
    void on_stopping() override;
    const char* backend_log_tag() const override {
        return "[ACE]";
    }

    void on_lane_records_read_locked() override;
    /// A hub states material and color only, so every other field goes back to the record.
    /// Material and color do too once the hub has stated the slot.
    void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) override;
    /// Material and color come back from the hub's kept reading; on ACEPRO they stay until its
    /// next frame.
    void after_override_cleared_locked(int slot_index, SlotInfo& slot) override;
    void configure_lane_record_store_locked(helix::ams::FilamentSlotOverrideStore& store) override;
    [[nodiscard]] bool publishes_firmware_copies() const override {
        return true;
    }
    [[nodiscard]] std::optional<helix::ams::Observation>
    firmware_identity_locked(int slot_index) const override;

    // Every command goes out through one of these, so each notes the activity that puts the
    // REST poll back on its full rate.
    AmsError execute_gcode(const std::string& gcode) override {
        rest_activity_.store(true);
        return AmsEngineBackend::execute_gcode(gcode);
    }
    AmsError execute_gcode(const std::string& gcode,
                           helix::SharedCallback<void()> on_complete) override {
        rest_activity_.store(true);
        return AmsEngineBackend::execute_gcode(gcode, std::move(on_complete));
    }
    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> on_complete,
                           helix::SharedCallback<void(const MoonrakerError&)> on_error,
                           bool silent) override {
        rest_activity_.store(true);
        return AmsEngineBackend::execute_gcode(gcode, std::move(on_complete), std::move(on_error),
                                               silent);
    }

    // The bridge's answers. The two data ones return whether anything shown changed.
    void parse_info_response(const nlohmann::json& data);
    bool parse_status_response(const nlohmann::json& data);
    bool parse_slots_response(const nlohmann::json& data);

    /// parse_ace_object's unit for an object that is no `ace_instance_N`.
    static constexpr int kNotAnInstance = -1;
    /// One Klipper status object: @p unit N for `ace_instance_N`, kNotAnInstance (which writes
    /// unit 0) for the ACEPRO manager and every single-object driver.
    void parse_ace_object(const nlohmann::json& data, int unit = kNotAnInstance);

  private:
    friend class AceTestAccess;

    static constexpr int kSlotsPerUnit = helix::ace::kSlotsPerUnit;
    static constexpr int kMaxUnits = helix::ace::kMaxUnits;

    // Which driver is talking

    /// From the weakest claim to the strongest. Raised by what a frame or answer shows, reset
    /// by on_started().
    enum class Surface {
        SingleObject, ///< One `ace` / `filament_hub` object, or the plain REST bridge: one unit
        AceProBridge, ///< ACEPRO, its slots arriving over the REST bridge: still one unit,
                      ///< INSTANCE= commands
        AceProObjects ///< ACEPRO, its `ace_instance_N` objects carrying the slots: each is a unit
    };
    Surface surface_ = Surface::SingleObject;

    /// Slot and dryer commands carry INSTANCE= (the ACEPRO driver acts on every
    /// unit it has when none is named).
    [[nodiscard]] bool names_unit_in_commands() const {
        return surface_ != Surface::SingleObject;
    }
    [[nodiscard]] bool shows_each_instance_as_unit() const {
        return surface_ == Surface::AceProObjects;
    }
    void raise_surface_locked(Surface seen) {
        surface_ = std::max(surface_, seen);
    }

    std::vector<std::string> discovered_instances_;
    /// Discovery listed `filament_hub`, which registers no ACE_RESET or ACE_RECOVER.
    bool native_hub_ = false;

    /// Pick the object of @p status to read slots from: `filament_hub`, then `ace`, then the
    /// lowest `ace_instance_N`. With @p require_slots only one whose `slots` array holds
    /// something; without, any that is not empty, since a notify frame carries only what
    /// changed. Never @p skip. @p matched_key takes the picked key.
    static const nlohmann::json* select_ace_object(const nlohmann::json& status,
                                                   std::string* matched_key,
                                                   bool require_slots = true,
                                                   const nlohmann::json* skip = nullptr);

    // Units and tools

    /// What the backend keeps for each ACE unit, by unit index. Apart from AmsUnit: a frame can
    /// name a unit before its slots arrive.
    struct UnitState {
        DryerInfo dryer = helix::ace::ace_pro_dryer_info();
        AmsAction action = AmsAction::IDLE; ///< The unit's own status word
        std::optional<bool> link;           ///< Unset until a frame states one
        /// The unit-local slot its driver is feed-assisting (-1 for none);
        /// unset until the unit has said.
        std::optional<int> feed_assist_slot;
        std::string model;    ///< e.g. "Anycubic Color Engine Pro"
        std::string protocol; ///< "ace1_json" (ACE Pro) or "ace2_proto" (ACE 2)
        std::string firmware;
        bool reported = false; ///< The driver has published this instance
    };
    std::vector<UnitState> unit_states_;

    /// The state of unit @p unit (negative reads as 0), grown to hold it.
    UnitState& unit_state_locked(int unit);
    /// Unit @p unit (negative reads as 0), creating the units up to it. The ones before it are
    /// placeholders, not connected, so its slots keep their numbers when those report.
    AmsUnit& unit_locked(int unit);
    /// Drop every unit at or past @p count: the bootstrap answer names every unit there is.
    void keep_units(size_t count);
    /// Renumber every slot and count the total. True when a unit that had slots moved.
    bool index_units_locked();
    /// Name the units after what they say about themselves (unit_states_).
    void apply_unit_identities_locked();
    /// The ACEPRO instance unit @p unit is.
    [[nodiscard]] int ace_instance_for_unit_locked(int unit) const {
        return shows_each_instance_as_unit() ? unit : rest_instance_;
    }
    /// Unit @p unit exists and is no gap in the instance chain, which answers no INSTANCE=.
    [[nodiscard]] bool unit_addressable_locked(int unit) const;

    /// The slot carrying the driver's tool number @p tool (-1 for none); drivers that publish
    /// no tool numbers number tools by slot.
    [[nodiscard]] int slot_for_tool_locked(int tool) const;
    /// The inverse, or -1 when ACEPRO has not named the slot's tool: guessing could name
    /// another unit's.
    [[nodiscard]] int tool_for_slot_locked(int slot_index) const;
    /// Publish the slots' tools as the tool map, empty while no slot names one.
    void publish_tool_map_locked();

    /// `<verb> INSTANCE=<instance> INDEX=<unit-local slot>`, or `<verb> INDEX=<slot>` on a
    /// driver that names no unit.
    [[nodiscard]] std::string slot_command_locked(const char* verb, int slot) const;
    /// ACE_SET_SLOT for @p info, or "" when it lacks the material or nozzle temperature the
    /// command requires.
    [[nodiscard]] std::string set_slot_gcode_locked(int slot_index, const SlotInfo& info) const;
    /// ` INSTANCE=<n>` for a dryer command, "" when the driver names no unit; an error when no
    /// unit answers to @p unit.
    [[nodiscard]] AmsError dryer_instance_locked(int unit, std::string& argument) const;

    // Reading a frame

    /// Read the initial query's answer, or turn to the REST bridge when it holds no slots.
    void adopt_initial_status(const nlohmann::json& status);
    /// Every instance object ascending, then @p primary (a slot-bearing object that is no
    /// instance), then the manager: the seat it states lands on slots already there. Returns
    /// the highest instance parsed plus one.
    int parse_instances_then_manager(
        const std::vector<std::pair<int, const nlohmann::json*>>& instances,
        const nlohmann::json* primary, const nlohmann::json* manager);
    void apply_ace_object_locked(const helix::ace::ObjectDelta& d, int unit);
    void apply_unit_identity_locked(const helix::ace::ObjectDelta& d, int unit);
    void apply_unit_climate_locked(const helix::ace::ObjectDelta& d, int unit_index);
    /// A frame's `slots` array onto unit @p unit_index. @p judge_inserts runs the insert check
    /// on it. True when anything shown changed.
    bool apply_unit_slots_locked(const std::vector<std::optional<helix::ace::SlotDelta>>& entries,
                                 int unit_index, bool judge_inserts);
    bool apply_slot_delta_locked(SlotInfo& slot, const helix::ace::SlotDelta& entry,
                                 bool judge_inserts);
    void apply_path_sensors_locked(const helix::ace::PathSensors& sensors);
    void stamp_path_sensors_locked(AmsUnit& unit) const;

    // What the driver is doing

    /// Resolve the action from every unit's own word and the driver's toolchange, and report
    /// it. Call after the seat and the path sensors. True when what shows changed.
    bool report_firmware_action_locked();
    /// The driver is working toward target_index_, not only remembering it for RESUME.
    [[nodiscard]] bool driver_changes_tool_locked() const;
    void forget_unit_motion_locked();

    /// The tool a toolchange is heading for, -1 when none is. A failed one leaves it set.
    int target_index_ = -1;
    std::optional<bool> toolchange_in_progress_; ///< Unset on a driver without it
    /// The action reported is the phase of a toolchange toward target_index_.
    bool driver_action_ = false;
    /// The outgoing strand has cleared the hub during this toolchange. The incoming one makes
    /// the sensor again, so only this tells the two phases apart.
    bool swap_hub_cleared_ = false;

    // The seat: which tool the driver has in the toolhead

    // Both return whether the seat moved.
    bool seat_from_local_index_locked(int slot_index);
    /// A tool whose unit has not reported yet is stated with no slot marked.
    bool seat_from_tool_locked(int tool);
    /// Take the LOADED stamp off, so what a frame parses is compared with what the last one
    /// said. Runs at the top of every parse.
    void clear_seated_slot_stamp_locked();
    /// Stamp the seated slot LOADED and publish filament_loaded. A slot's own status word never
    /// says it: "loaded" is a word for a filled bay on one driver and absent on the others.
    /// Runs at the bottom of every parse. True when filament_loaded changed.
    bool apply_seated_slot_stamp_locked();
    /// The seated tool's filament reaches the nozzle.
    [[nodiscard]] bool seat_at_nozzle_locked() const;
    /// The driver names a seated tool, idle, but both path sensors read clear: a feed it paused
    /// on (#1678).
    [[nodiscard]] bool path_empty_under_seat_locked() const;

    bool seat_loaded_ = false; ///< Before the path sensors are weighed
    int seated_stamp_slot_ = -1;
    SlotStatus seated_stamp_prev_ = SlotStatus::UNKNOWN; ///< What the stamp covers
    /// The driver states the seat itself, so the end of a load or unload claims none: it may
    /// have declined the change without an error (#1676).
    bool manager_states_seat_ = false;

    /// An unloaded strand parks short of the hub, so with the sensors published they say where
    /// it is (#1678).
    bool path_sensors_seen_ = false;
    bool rdm_sensor_ = false;
    bool toolhead_sensor_ = false;

    /// An idle, filled slot whose strand the driver left staged at the hub.
    [[nodiscard]] bool slot_parked_at_hub_locked(int slot_index) const;
    std::set<int> parked_slots_;

    // What is in a bay

    /// Judge a spool put into @p slot against its record, now or once its tag read lands.
    void check_insert_locked(SlotInfo& slot, const helix::ams::SpoolEvidence& read);
    void judge_insert_locked(SlotInfo& slot, const helix::ams::SpoolEvidence& inserted);
    /// True when another spool's record was cleared.
    bool judge_insert_locked(SlotInfo& slot, const std::optional<helix::ams::SpoolEvidence>& before,
                             const helix::ams::SpoolEvidence& inserted);
    void judge_waiting_inserts();
    void note_tag_frame_locked(int slot_index, const helix::ace::SlotDelta& entry,
                               std::optional<bool> present);
    /// Forget every bay's past: a new session, or units that moved.
    void forget_bay_history_locked();

    /// Inserts waiting for their tag read, with the parse passes each has waited.
    std::unordered_map<int, int> pending_insert_reads_;
    /// The last finished tag read per bay. Kept while the bay is empty: it is what the next
    /// spool is compared with.
    std::unordered_map<int, helix::ams::SpoolEvidence> last_spool_evidence_;
    /// Inserts decided while no lane record was open to act on: what the bay held before the
    /// first and what the last one read.
    std::unordered_map<
        int, std::pair<std::optional<helix::ams::SpoolEvidence>, helix::ams::SpoolEvidence>>
        unjudged_inserts_;
    std::unordered_map<int, helix::ams::TagReading> tag_readings_;
    /// ACE_SET_SLOT makes ACEPRO read a tagged spool again, and the tag's material then
    /// replaces the one just set: the material of the tag each slot was edited over, until the
    /// bay empties.
    std::unordered_map<int, std::string> edited_over_tag_;

    // The hub's reading against the lane record

    /// File @p hub as the lane's Firmware source. Off ACEPRO, which stores edits, what the lane
    /// record states stands over it.
    void file_hub_reading_locked(int slot_index, helix::ams::Observation hub);
    /// The same with the kept reading, for a record that came, changed or went between frames.
    void refile_hub_reading_locked(int slot_index);
    void repaint_locked(int slot_index, SlotInfo& slot);
    /// The hub's last reading per slot, as stated.
    std::map<int, helix::ams::Observation> hub_readings_;
    /// The hub's last nozzle range per slot, {min, max}: what a slot shows once the record that
    /// stood over it is gone.
    std::unordered_map<int, std::pair<int, int>> hub_temps_;
    void show_hub_temps_locked(int slot_index, SlotInfo& slot) const;

    // The record's `fingerprint` is the material the hub stated for the spool it describes.
    // Another material from the hub makes the record doubtful, and the user is asked:
    // FILAMENT_BACKEND_ACE.md § "Slot edits".

    /// Compare every hub reading with its record, after each read of the records.
    void compare_hub_materials();
    [[nodiscard]] bool tag_put_back_locked(int slot_index, const std::string& material) const;
    /// The user is saving the slot. An edit that @p names_spool (its material or spool link)
    /// takes the hub's present material with it; any other only fills in a missing one.
    void describe_hub_material_locked(int slot_index, bool names_spool);
    /// A record HelixScreen signed that says something about the slot's spool.
    [[nodiscard]] bool own_record_locked(int slot_index) const;
    void save_hub_material(int slot_index, const std::string& material);
    /// The material each record was last given without the user: a refused write reads the
    /// records again, so repeating it would never end. Main thread.
    std::unordered_map<int, std::string> hub_material_saved_;

    // Where the lane records live: FILAMENT_BACKEND_ACE.md § "Slot edits". On ACEPRO no store is
    // open until the driver's config has answered and the records are where it says. Main thread.

    [[nodiscard]] static helix::ams::ExtrasFields private_extras_fields();
    /// Read the driver's config, then keep_lane_records_in() what it says.
    void ask_lane_sync();
    void retry_lane_sync();
    void keep_lane_records_in(const std::string& ns);
    /// Taken as Klipper leaves ready, before the driver's next start, and again at each ask.
    void remember_own_records_locked();
    static constexpr uint32_t kLaneSyncRetryMs = 10000;
    /// The latest ask; an answer to an earlier one is dropped.
    uint64_t lane_sync_ask_ = 0;
    bool lane_records_homeless_ = false;
    /// One move at a time: a second would read the home key the first is about to change.
    bool lane_move_out_ = false;
    /// lane_data's records of ours as they stood before Klipper restarted: the driver writes
    /// over them as soon as its sync comes on. Empty once their home is known.
    std::unordered_map<int, helix::ams::LaneDataRecord> records_before_restart_;

    // The REST bridge, polled on its own thread or pushed by the HelixPrint plugin

    void start_rest_fallback();
    void stop_rest_fallback();
    void rest_polling_loop();
    void poll_info();
    void poll_status();
    void poll_slots();
    /// Whether the REST thread polls the data endpoints on this pass.
    static bool rest_data_poll_due(bool pushing, std::chrono::steady_clock::duration since_last,
                                   bool idle = false);
    /// Tell the REST thread whether anything is under way that needs the full rate. The thread
    /// must not take mutex_ itself: on_stopping() joins it with mutex_ held.
    void refresh_rest_busy();

    // What an answer does, polled or pushed.
    void apply_rest_status(const nlohmann::json& result);
    void apply_rest_slots(const nlohmann::json& result);
    /// Count a failed /status read, and tell the user once about a bridge that never answered.
    void note_rest_status_failure(const std::string& error);

    void on_vendor_state(const nlohmann::json& payload);
    /// Fold in whether the plugin pushes now, polling once when that owes a read.
    void refresh_vendor_push();

    static constexpr int kPollIntervalMs = 500;
    /// Data poll period with nothing under way.
    static constexpr std::chrono::seconds kIdlePollInterval{2};
    /// How long the full rate outlasts the last activity, a start included.
    static constexpr std::chrono::seconds kPollSettleWindow{10};
    static constexpr int kMaxDataFetchFailures = 3;

    static constexpr const char* kVendorPushFeature = "vendor_ace";
    static constexpr const char* kVendorPushVendor = "ace";
    static constexpr int kVendorPushMinVersion = 1;
    helix::VendorStateTracker vendor_push_;

    /// Expires what the last session asked for: the initial query and the bridge polls. The
    /// base's lifetime_ outlives a stop.
    helix::AsyncLifetimeGuard session_;
    bool use_rest_fallback_{false};
    int rest_instance_ = 0; ///< The ACEPRO instance the bridge's /status says it serves

    std::atomic<bool> info_fetched_{false};
    std::atomic<int> info_fetch_failures_{0};
    std::atomic<bool> rest_data_ok_{false}; ///< A data endpoint has answered once
    std::atomic<int> data_fetch_failures_{0};
    std::atomic<int> rest_data_polls_{0}; ///< Passes that polled the data endpoints
    std::atomic<bool> rest_busy_{false};
    /// A command went out or an answer brought a change; the REST thread takes it.
    std::atomic<bool> rest_activity_{false};
    std::thread rest_polling_thread_;
    std::atomic<bool> rest_stop_requested_{false};
    std::condition_variable rest_stop_cv_;
    std::mutex rest_stop_mutex_;

    // Features the driver may publish

    EngineDryer dryer_{*this};

    [[nodiscard]] helix::printer::DeviceAction feed_assist_action_locked() const;
    /// The slot a manual feed, retract or assist acts on.
    [[nodiscard]] AmsError device_action_slot_locked(int& slot) const;

    bool ace_pro_enabled_seen_ = false;
    bool ace_pro_enabled_ = true;
    helix::BypassMacros bypass_macros_;
    helix::BypassMacros bypass_detected_; ///< Before the owner's own choice
    std::vector<std::string> bypass_macro_options_;

    [[nodiscard]] helix::printer::EndlessSpoolConfig endless_spool_config_locked() const;
    /// Slots whose status word is exactly "ready", the only swap targets the driver considers.
    std::set<int> driver_ready_slots_;
    bool endless_spool_seen_ = false;
    bool endless_spool_on_ = false;
    std::string endless_spool_mode_ = "exact"; ///< "exact", "material" or "next"
};

} // namespace helix

#endif // HELIX_HAS_ACE

// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_active_spool_switcher.h"
#include "ams_backend.h"
#include "async_lifetime_guard.h"
#include "core/timer_guard.h"
#include "filament_slot_override_store.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "lane_apply.h"
#include "reactor_clock.h"
#include "subscription_guard.h"

#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace helix {

/// A filament backend's connection to Moonraker. Here belongs what every backend on a printer
/// needs whatever it can do: the lifecycle, status frames in, G-code out (homed first where
/// asked), who may act right now, and the lane records. What an operation, an edit or a drying
/// cycle is belongs to AmsEngineBackend, the base of every backend but AmsBackendLaneStatus,
/// which shows lanes another program runs.
class AmsSubscriptionBackend : public AmsBackend, public helix::IActiveSpoolSwitcherReport {
  public:
    /// A record that only holds extras (holds_extras_only(), beside AFC's or Happy Hare's own)
    /// keeps no colors.
    [[nodiscard]] bool stores_multi_color() const override;
    /// Such a record states no colors, nor a translucency the firmware does not state, so an edit
    /// of them has no echo to wait for.
    void narrow_edit_to_echoes(helix::ams::Observation& edit) const override;
    AmsSubscriptionBackend(IMoonrakerAPI* api, helix::IMoonrakerClient* client);
    ~AmsSubscriptionBackend() override;

    // Lifecycle: a backend uses the hooks below
    AmsError start() final;
    void stop() final;
    void release_subscriptions() final;
    [[nodiscard]] bool is_running() const final;

    /// Read this backend's lane records from Moonraker and show what they hold. Runs at connect,
    /// after each write of ours and every kLaneRecordPollPeriod, since Moonraker announces no
    /// database change. One read at a time: asked while one is out, one more follows it. Main
    /// thread.
    void refresh_lane_records();

    /// refresh_lane_records() on the next turn of the main loop, for a caller that holds mutex_.
    void schedule_lane_refresh();

    void request_resync() override;

    /// False from the store opening until its first read lands. A read that fails is tried again by
    /// the poll.
    [[nodiscard]] bool lane_records_ready() const override {
        return !lane_records_unread_;
    }

    /// In the store open_lane_record_store() built: lane_data, or the extras namespace where the
    /// firmware owns lane_data.
    [[nodiscard]] bool holds_bypass_record() const override {
        return true;
    }
    [[nodiscard]] bool lane_records_private() const override;
    [[nodiscard]] uint64_t lane_record_reads() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return lane_record_reads_;
    }
    [[nodiscard]] std::optional<helix::ams::FilamentSlotOverride> bypass_record() const override;
    /// Written at bypass_lane_index_locked(). One of ours at an earlier index is deleted; a slot's
    /// own record there is never overwritten.
    void publish_external_spool_lane(const helix::ams::FilamentSlotOverride* record) override;

    void set_event_callback(EventCallback callback) final;

    [[nodiscard]] AmsAction get_current_action() const final;
    void on_klipper_restarted() override;
    [[nodiscard]] int get_current_tool() const final;
    [[nodiscard]] int get_current_slot() const final;
    [[nodiscard]] bool is_filament_loaded() const final;
    [[nodiscard]] SlotInfo get_slot_info(int slot_index) const override;

    // Filament operations. Each checks and claims (run_filament_op()), then calls its do_* hook, so
    // no backend can leave the check out.
    AmsError load_filament(int slot_index) final;
    AmsError load_filament_measured(int slot_index) final;
    /// Refuses a @p slot_index that is neither a slot nor an unload sentinel (kActiveHeadSlot,
    /// kExternalSpoolSlot, kClearToolheadSlot); those reach do_unload_filament() as they are.
    AmsError unload_filament(int slot_index) final;
    AmsError select_slot(int slot_index) final;
    AmsError change_tool(int tool_number) final;

    /// One claim covers the whole batch.
    AmsError load_filament_batch(const std::vector<int>& slots) final;

    /// Refuses an action get_device_actions() does not list or lists disabled, and one that moves
    /// the machine while a print holds the printer; then do_execute_device_action().
    AmsError execute_device_action(const std::string& action_id, const std::any& value = {}) final;

    /// The same, then do_run_device_action().
    AmsError run_device_action(const std::string& action_id, const std::any& value,
                               DeviceActionDone on_done) final;

    [[nodiscard]] bool device_action_running() const final {
        return tracked_run_active_.load();
    }

    [[nodiscard]] std::vector<int> get_tool_mapping() const override;

    /// What the tag readers report for the lane tag_lane_name() names.
    [[nodiscard]] std::optional<helix::lane_tags::LaneTag> lane_tag(int slot_index) const override;
    [[nodiscard]] bool component_switches_active_spool() const override;
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::IActiveSpoolSwitcherReport>()) {
            return static_cast<helix::IActiveSpoolSwitcherReport*>(this);
        }
        return AmsBackend::capability(tag);
    }
    void retain_switchers(const std::vector<std::string>& printer_objects) override;
    void drop_unstated_switchers(const nlohmann::json& whole_status) override;

    /// For a backend that implements IEditFollowUp: refuses while a print holds the printer, paused
    /// included, then do_run_edit_follow_up().
    AmsError run_edit_follow_up(int slot_index, const SlotInfo& before, const SlotInfo& after);
    AmsError unload_filament_batch(const std::vector<int>& slots) final;

    /// With nothing in flight this sends nothing and succeeds: each cancel command (CANCEL_PRINT,
    /// an unload, a driver unlock) is only right while something runs.
    AmsError cancel() final;

    // Public for AmsState and tests
    void emit_event(const std::string& event, const std::string& data = "");
    virtual AmsError execute_gcode(const std::string& gcode);
    /// @p on_complete runs once Klipper is through the script, on the main thread behind every
    /// status frame that came before the answer, and not at all once the backend is gone.
    virtual AmsError execute_gcode(const std::string& gcode,
                                   helix::SharedCallback<void()> on_complete);
    /// Also @p on_error, for a caller with state to unwind; on the main thread too, except that
    /// without an IMoonrakerAPI it runs at once, on the caller's stack.
    ///
    /// @p silent keeps the answer's timeout from showing a toast: leave it for a long macro that a
    /// status signal ends.
    virtual AmsError execute_gcode(const std::string& gcode,
                                   helix::SharedCallback<void()> on_complete,
                                   helix::SharedCallback<void(const MoonrakerError&)> on_error,
                                   bool silent = true);

    /// Virtual for tests, which have no PrinterState to read it from.
    [[nodiscard]] virtual bool toolhead_homed() const;

    /// Send @p gcode, with a G28 first when the toolhead is not homed. Returns at once. Main thread
    /// only: toolhead_homed() reads a subject.
    ///
    /// @param on_complete as in execute_gcode()
    /// @param on_error a G28 or a script that failed; without one the failure is logged and the
    /// action goes to IDLE
    /// @param timeout_ms for the script; the G28 has kHomingTimeoutMs
    /// @param skip_homing for firmware macros that home by themselves
    /// @param silent as in execute_gcode()
    /// @param caller_surfaces_errors whether @p on_error shows the user something; unset when it
    /// exists. False for one that only logs, so GcodeErrorRouter keeps the report.
    /// @param on_predispatch_error takes the place of @p on_error while the script is unsent (the
    /// G28 failed): what @p on_error would unwind was never set up, and Klipper would reject the
    /// unwinding with a second error
    /// @param bypass_busy_gate past IMoonrakerAPI's gate, which sends a heater or fan script
    /// without callbacks while a blocking operation runs: only for a sequence that cannot go on
    /// without the answer
    /// @param still_wanted asked once a G28 is over; false leaves @p gcode unsent and calls
    /// nothing, so whoever answers false ends the operation
    AmsError ensure_homed_then(
        std::string gcode, helix::SharedCallback<void()> on_complete = nullptr,
        helix::SharedCallback<void(const MoonrakerError&)> on_error = nullptr,
        uint32_t timeout_ms = IMoonrakerAPI::kAmsOperationTimeoutMs, bool skip_homing = false,
        bool silent = true, std::optional<bool> caller_surfaces_errors = std::nullopt,
        helix::SharedCallback<void(const MoonrakerError&)> on_predispatch_error = nullptr,
        bool bypass_busy_gate = false, helix::SharedCallback<bool()> still_wanted = nullptr);

    void repaint_slot_from_lane(int slot_index) override;

    /// Clears the slot identity_slot_locked() names, then after_override_cleared_locked(). A
    /// backend whose firmware keeps its own copy clears that in an override around this.
    void clear_slot_override(int slot_index) override;
    void on_spool_replaced(int slot_index) override;

  protected:
    /// What the current operation step projects to, for a backend whose action follows a step
    /// model. Caller holds mutex_.
    [[nodiscard]] virtual std::optional<AmsAction> step_action_locked() const {
        return std::nullopt;
    }
    /// system_info_.action as published. Caller holds mutex_.
    [[nodiscard]] AmsAction published_action_locked() const {
        return project_action(system_info_.action, step_action_locked());
    }

    /// No slot known yet answers not-connected, not a bad number: that is not the caller's mistake.
    /// Caller holds mutex_.
    [[nodiscard]] AmsError validate_slot_index_locked(int slot_index) const;
    [[nodiscard]] AmsError validate_slot_index(int slot_index) const;
    /// One past the last valid slot index. Caller holds mutex_.
    [[nodiscard]] virtual int slot_index_bound_locked() const {
        return system_info_.total_slots;
    }

    /// Where the bypass spool's record goes: one past the lanes, so a slicer reading lane_data sees
    /// it as the next one. -1 while no lane is known. Caller holds mutex_.
    [[nodiscard]] virtual int bypass_lane_index_locked() const {
        return system_info_.total_slots > 0 ? system_info_.total_slots : -1;
    }

    /// Take off a SlotInfo that is kept between frames (AD5X IFS, Happy Hare) what only the lane
    /// states, before the lane is painted on it again: a field would outlive the record that stated
    /// it. Nothing to do where every frame rebuilds the slot. Caller holds mutex_.
    virtual void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
        (void)slot_index;
        (void)slot;
    }

    /// What get_slot_info() copies, or nullptr. Caller holds mutex_.
    [[nodiscard]] virtual const SlotInfo* slot_info_locked(int slot_index) const {
        return system_info_.get_slot_global(slot_index);
    }

    /// After the subscription, running, without mutex_: may send and emit.
    virtual void on_started() {}

    /// Before the subscription goes, with mutex_ held.
    virtual void on_stopping() {}

    /// At the end of stop(), without mutex_: may send and emit.
    virtual void on_stopped() {}

    /// The SlotInfo get_slot_info() serves, for a backend that paints it only while it parses a
    /// frame: a lane written from outside then shows at once, where an idle machine may send no
    /// frame for long. nullptr for one that reads its slots again on a short poll. Caller holds
    /// mutex_.
    virtual SlotInfo* cached_slot_locked(int slot_index) {
        (void)slot_index;
        return nullptr;
    }

    /// The SlotInfo clear_slot_override() clears, or nullptr. Caller holds mutex_.
    [[nodiscard]] virtual SlotInfo* identity_slot_locked(int slot_index) {
        return system_info_.get_slot_global(slot_index);
    }

    /// What else the backend clears with @p slot. Caller holds mutex_.
    virtual void after_override_cleared_locked(int slot_index, SlotInfo& slot) {
        (void)slot_index;
        (void)slot;
    }

    /// clear_slot_override() also clears a slot with no SlotInfo yet (before the first frame, after
    /// a topology change).
    [[nodiscard]] bool clears_override_without_slot() const {
        return traits().clears_override_without_slot;
    }

    /// Refuse to start (tools not discovered yet). Caller holds mutex_.
    virtual AmsError additional_start_checks() {
        return AmsErrorHelper::success();
    }

    /// Takes a notify_status_update frame, `{"params": [{status}, eventtime]}`: reads the tag
    /// readers, then calls handle_status().
    void handle_status_update(const nlohmann::json& notification);
    /// The same for a frame that came in at @p arrived, local monotonic clock.
    void handle_status_update(const nlohmann::json& notification,
                              helix::ReactorClock::LocalClock::time_point arrived);

    /// Klipper's eventtime (reactor clock, seconds) of the frame handle_status() is reading; 0 for
    /// one without, such as the first snapshot.
    double status_eventtime_ = 0.0;

    /// Klipper's reactor clock measured from each frame's eventtime, so a deadline Klipper
    /// publishes (a dryer's end, a heater off) counts down between frames. Guarded by mutex_.
    helix::ReactorClock reactor_clock_;
    /// What reactor_clock_ and the held clears read. start() copies it into the WebSocket callback,
    /// so a test replaces it before that.
    std::function<helix::ReactorClock::LocalClock::time_point()> local_clock_ = [] {
        return helix::ReactorClock::LocalClock::now();
    };
    /// Negative once passed. Caller holds mutex_.
    [[nodiscard]] std::optional<double>
    reactor_seconds_until_locked(std::optional<double> deadline) const {
        return reactor_clock_.seconds_until(deadline, local_clock_());
    }

    /// Parse `{<object_name>: <fields>, ...}`, from a frame or a printer.objects.query. Main
    /// thread.
    virtual void handle_status(const nlohmann::json& status) = 0;

    /// Like "[AMS AFC]".
    virtual const char* backend_log_tag() const = 0;

    /// What a backend sends for a public operation. The checks are done and the claim is held: do
    /// not check again, and forward to a sibling do_* rather than the public operation, which the
    /// claim would refuse. Called without mutex_: take it for state, never across the send.
    virtual AmsError do_load_filament(int slot_index) = 0;
    virtual AmsError do_load_filament_measured(int slot_index) {
        (void)slot_index;
        return AmsErrorHelper::not_supported("Measured load");
    }
    /// For a backend that implements ILoadHeadChoice: load_filament() into @p head, checked and
    /// claimed the same way.
    AmsError run_load_into_head(int slot_index, int head);
    virtual AmsError do_load_into_head(int slot_index, int head) {
        (void)slot_index;
        (void)head;
        return AmsErrorHelper::not_supported("Choosing the head a load feeds");
    }
    virtual AmsError do_unload_filament(int slot_index) = 0;
    virtual AmsError do_select_slot(int slot_index) = 0;
    virtual AmsError do_change_tool(int tool_number) = 0;
    /// For a backend that implements IToolPark: not_supported() unless @p supported, then checked
    /// and claimed as the other operations, since parking moves the toolhead.
    AmsError run_park_active_tool(bool supported);

    virtual AmsError do_park_active_tool() {
        return AmsErrorHelper::not_supported("Tool park");
    }

    /// Load or unload @p slots as one operation.
    virtual AmsError do_filament_batch(const std::vector<int>& slots, bool load) {
        (void)slots;
        (void)load;
        return AmsErrorHelper::not_supported("Batch filament ops");
    }

    /// Reached only while something is in flight, without mutex_, on the main thread.
    virtual AmsError do_cancel() = 0;

    /// Selecting a slot moves the toolhead, so a print refuses it as it refuses a load. Happy
    /// Hare's MMU_SELECT moves only the selector; on a Snapmaker U1 a select is a tool change.
    [[nodiscard]] bool select_slot_moves_toolhead() const {
        return traits().select_slot_moves_toolhead;
    }

    /// What a command needs of the backend before it goes out, each on top of the one before.
    enum class Need {
        Started, ///< the backend runs
        Idle,    ///< and nothing is under way, and the unit answers (IUnitLink)
        NoPrint, ///< and refuse_if_printing() lets it move the toolhead
    };
    /// Success, or the refusal the user reads. Ask it in the critical section that also
    /// decides what to send. Caller holds mutex_.
    [[nodiscard]] AmsError ready_for_locked(Need need) const;

    /// Whether the public filament operations ask for Need::Idle. Without it only the unit's
    /// link, another operation of ours and a print refuse them.
    [[nodiscard]] virtual bool filament_ops_need_idle() const {
        return true;
    }

    /// Refuse an operation that moves the toolhead while a print owns it: while PRINTING, and while
    /// PAUSED where paused_refuses_filament_ops(). Otherwise a pause is when a runout is recovered.
    /// Allows it without an IMoonrakerAPI, where the print state is unknown.
    ///
    /// @param paused_blocks also refuse while PAUSED, for an operation the job cannot resume after
    /// (it leaves nothing on the carriage)
    AmsError refuse_if_printing(bool paused_blocks = false) const;

    /// The same for a load, by print_blocks_filament_load(): where the macro's home is skipped once
    /// homed, a paused job may load if the toolhead is homed and the load unloads nothing first.
    AmsError refuse_load_if_printing() const;

    /// Refuse what moves the machine while a print holds the printer, paused or not. Allows it
    /// without an IMoonrakerAPI.
    AmsError refuse_motion_if_printing() const;

    /// PRINTING or PAUSED. False without an IMoonrakerAPI. Virtual so tests can print.
    [[nodiscard]] virtual bool print_holds_printer() const;

    /// A switch Klipper rejects emits kEventEndlessSpoolRefused, so the control goes back to what
    /// the backend reports. @p on_sent runs once Klipper has run it.
    AmsError send_endless_spool_switch(const std::string& gcode,
                                       std::function<void()> on_sent = {});

    virtual AmsError do_execute_device_action(const std::string& action_id, const std::any& value) {
        (void)value;
        return AmsErrorHelper::not_supported("Device action " + action_id);
    }

    /// By default do_execute_device_action(), done as soon as that is sent.
    virtual AmsError do_run_device_action(const std::string& action_id, const std::any& value,
                                          DeviceActionDone on_done);

    virtual AmsError do_run_edit_follow_up(int slot_index, const SlotInfo& before,
                                           const SlotInfo& after) {
        (void)slot_index;
        (void)before;
        (void)after;
        return AmsErrorHelper::not_supported("Edit follow-up");
    }

    /// For a backend that has no mapping command: only can_set_tool_mapping()'s answer.
    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override;

    /// Mark a tracked device action as sent; false when one already is. For a
    /// do_run_device_action() that answers later: call end_tracked_run() on either answer and on a
    /// failed send.
    [[nodiscard]] bool begin_tracked_run();
    void end_tracked_run();

    /// Build this backend's lane record store (lane_data, or the extras namespace where the
    /// firmware owns that) and read it. Takes mutex_.
    void open_lane_record_store(std::string backend_id,
                                std::string ns = helix::ams::kLaneDataNamespace);

    /// Set up a fresh store before its first read. Caller holds mutex_.
    virtual void configure_lane_record_store_locked(helix::ams::FilamentSlotOverrideStore& store) {
        (void)store;
    }

    /// overrides_ now holds a new read, and nothing is filed or repainted yet: for state derived
    /// from the records. Caller holds mutex_.
    virtual void on_lane_records_read_locked() {}

    /// Read the records again and repaint every slot, for a backend that learned what they
    /// describe. Main thread.
    void reread_lane_records();

    /// False while the records describe something other than the slots (OpenAMS with
    /// openams_spoolman keeps lane_data per tool): a read is then kept, but not filed on the lanes.
    [[nodiscard]] virtual bool lane_records_describe_slots() const {
        return true;
    }

    /// Lanes nobody edited get a copy of what the firmware states in lane_data
    /// (sync_firmware_copies()): where the firmware reads a spool's material and color and writes
    /// no lane_data itself.
    [[nodiscard]] virtual bool publishes_firmware_copies() const {
        return false;
    }
    /// The material and color the firmware last stated for the slot, less what it filled in by
    /// itself. Without a material the slot has no copy; nullopt leaves one that stands. Caller
    /// holds mutex_.
    [[nodiscard]] virtual std::optional<helix::ams::Observation>
    firmware_identity_locked(int /*slot_index*/) const {
        return std::nullopt;
    }
    /// Whether a slot count of 0 is the firmware's word, not one still unread: every copy then
    /// goes. Caller holds mutex_.
    [[nodiscard]] virtual bool firmware_states_no_slots_locked() const {
        return false;
    }

    /// Read the backend's own plain keys (FilamentSlotOverrideStore::load_key_async()) with every
    /// read of the records. Main thread, without mutex_.
    virtual void refresh_backend_keys(helix::ams::FilamentSlotOverrideStore& store) {
        (void)store;
    }

    /// Take off a record's reading the fields the firmware holds, so it cannot fill one the
    /// firmware states as unset. Main thread.
    virtual void drop_firmware_held_fields(helix::ams::Observation& record) const {
        (void)record;
    }

    /// Before @p record is filed, take back what the lane's Firmware source states and yields to a
    /// record, so the record shows now, not with the next frame. Without mutex_.
    virtual void reconcile_firmware_for_record(int slot_index,
                                               const helix::ams::Observation& record) {
        (void)slot_index;
        (void)record;
    }

    /// Save @p info as the slot's record (stage_user_override()), with @p material in place of its
    /// own. Caller holds mutex_.
    void persist_user_record_locked(int slot_index, const SlotInfo& info);
    void persist_user_record_locked(int slot_index, const SlotInfo& info,
                                    const std::string& material);

    /// The same where the firmware holds the lane's color and material: those reach it by the
    /// edit's own command, so the record keeps what it has (mirror_firmware_identity_locked()) and
    /// never states a value the firmware has not taken. Translucency too where
    /// firmware_states_translucency(). Caller holds mutex_.
    void persist_record_beside_firmware_locked(int slot_index, const SlotInfo& info);

    /// An edit of @p slot_index goes to the printer, which may refuse it: a record that states
    /// the lane's color and material is not saved until answer_record_save(). Moonraker keeps the
    /// old one, so a refusal the app is no longer there for cannot leave the refused values behind.
    /// Caller holds mutex_.
    void hold_record_save_locked(int slot_index);
    /// One edit was answered; the last answer saves what is due. Takes mutex_.
    void answer_record_save(int slot_index);

    /// The firmware keeps a filament's alpha beside its color and states it back.
    [[nodiscard]] virtual bool firmware_states_translucency() const {
        return false;
    }

    /// `loaded` = false in the slot's record, its identity gone unless @p keep_identity. Nothing
    /// without a record. Takes mutex_.
    void lane_emptied(int slot_index, bool keep_identity) override;
    /// The spool of an edit still waiting for its echo left. Takes mutex_.
    void forget_edit_awaiting_echo(int slot_index);

    /// Copy what the firmware states into the slot's record, for the readers of lane_data
    /// (OrcaSlicer, another HelixScreen). Not before the first read lands, or a bare record would
    /// replace the stored one; not into another writer's record or a private store. @p translucent
    /// where the firmware states one. True when the record changed. Caller holds mutex_.
    bool mirror_firmware_identity_locked(int slot_index, uint32_t color,
                                         const std::string& material,
                                         std::optional<bool> translucent = std::nullopt);

    /// Restate a pending edit as the firmware will store it (material normalized, color snapped,
    /// weights rounded), so it ends with that echo, not with the timeout. Takes mutex_ when @p
    /// color is given.
    void restate_pending_as_stored(int slot_index, std::optional<uint32_t> color,
                                   const std::string& material,
                                   std::optional<float> remaining_weight_g = std::nullopt,
                                   std::optional<float> total_weight_g = std::nullopt);
    /// Put @p slot_index's record back as it was before an edit the printer refused (none:
    /// delete it). Caller holds mutex_.
    void put_record_back_locked(int slot_index,
                                const std::optional<helix::ams::FilamentSlotOverride>& record);

    /// Save the slot's staged record. A failure is shown and withdraws the pending edit. Takes
    /// mutex_.
    void persist_override(int slot_index, const char* noun = "Override");

    /// Shows the reading, and persist_slot_weight() when @p persist. Takes mutex_.
    void update_slot_weight_impl(int slot_index, float remaining_weight_g, float total_weight_g,
                                 bool persist) override;

    /// A backend that also writes a weight to its firmware overrides the first.
    void persist_slot_weight(int slot_index, float remaining_weight_g,
                             float total_weight_g) override;
    void persist_external_identity_impl(int slot_index,
                                        const helix::ams::Observation& spoolman) override;

    /// Forget the slot's record in memory and in the store, and reset its lane. @p slot, when
    /// given, loses all but kept_on_clear(). Caller holds mutex_.
    void clear_override_locked(int slot_index, SlotInfo* slot, helix::ams::WriteCause cause);

    /// The machine's reading of the lane changed to another filament: a spool was swapped, or
    /// another HelixScreen edited the lane and saves its record only once the printer has taken
    /// the edit. So the record is kept, and no reading writes it, until it is read again
    /// kHeldClearDelay later: one another client has restated since stays, any other is cleared.
    /// A reading that moves again starts the delay over. True when the record was cleared at once,
    /// which it is without a store: then no other client shares it. @p slot is the machine's
    /// reading, not yet painted with the record. Caller holds mutex_.
    bool clear_after_reread_locked(int slot_index, SlotInfo& slot);
    /// The lane's record waits for that read. Caller holds mutex_.
    [[nodiscard]] bool clear_held_locked(int slot_index) const {
        return held_clears_.count(slot_index) != 0;
    }
    /// The lane's record describes what is in it after all. Caller holds mutex_.
    void keep_held_record_locked(int slot_index) {
        held_clears_.erase(slot_index);
    }
    /// bind_fingerprint_persistence() for this backend's records. Caller holds mutex_.
    void bind_fingerprints_locked(helix::ams::SlotFingerprintTracker& tracker);

    /// on_spool_replaced(), and a record cleared because the machine reports another spool. Caller
    /// holds mutex_.
    virtual void on_spool_replaced_locked(int /*slot_index*/) {}

    /// Call before taking a link off a record without an edit, so take_dropped_local_links() names
    /// the registry spool that left. Caller holds mutex_.
    void note_local_link_dropped_locked(int slot_index);

    /// What a clear leaves on the slot because the firmware states it. The rest goes at once, so
    /// the clear shows in the next get_slot_info().
    [[nodiscard]] virtual helix::ams::KeptOnClear kept_on_clear() const {
        return {};
    }

    IMoonrakerAPI* api_;
    helix::IMoonrakerClient* client_;
    mutable std::mutex mutex_;
    AmsSystemInfo system_info_;
    /// What every tag reader reports, by source. Guarded by mutex_.
    helix::lane_tags::Board lane_tags_;
    std::atomic<bool> running_{false};

    /// Its tokens expire with the backend, so a late callback never touches it (#621).
    helix::AsyncLifetimeGuard lifetime_;

    /// The user's records by slot, and the Moonraker database store behind them, null until
    /// open_lane_record_store(). Guarded by mutex_.
    std::unique_ptr<helix::ams::FilamentSlotOverrideStore> override_store_;
    std::unordered_map<int, helix::ams::FilamentSlotOverride> overrides_;

    /// Wakes the workers asleep in debounce_wait() when the backend goes. Shared, since they
    /// outlive it.
    struct DebounceCancel {
        std::mutex mutex;
        std::condition_variable cv;
        bool cancelled = false;
    };
    std::shared_ptr<DebounceCancel> debounce_cancel_ = std::make_shared<DebounceCancel>();
    /// Sleep @p window on a worker thread. False when the backend is gone: return without touching
    /// it.
    static bool debounce_wait(const std::shared_ptr<DebounceCancel>& cancel,
                              std::chrono::milliseconds window);

  protected:
    /// Withdraw expired pending edits, then refresh_lane_records(). Main thread.
    void poll_lane_records();

    /// The slot's record as last read, before anything was taken off it, or nullptr. Main thread.
    [[nodiscard]] const nlohmann::json* lane_record_wire(int slot_index) const {
        const auto it = lane_wire_seen_.find(slot_index);
        return it == lane_wire_seen_.end() ? nullptr : &it->second;
    }

  private:
    static constexpr std::chrono::seconds kLaneRecordPollPeriod{10};

    /// The other screen saves once Klipper has answered its edit, measured at one second after the
    /// reading on a K2. Three leaves room for a busy host.
    static constexpr std::chrono::milliseconds kHeldClearDelay{3000};

    struct HeldClear {
        /// A read sent before this may miss the other client's save.
        std::chrono::steady_clock::time_point due;
        /// The record as last read when the reading moved.
        helix::ams::FilamentSlotOverride before;
        /// The slot as the machine reads it, before the record is painted over it: what
        /// kept_on_clear() keeps.
        SlotInfo read;
    };
    std::unordered_map<int, HeldClear> held_clears_; ///< by slot; guarded by mutex_
    helix::ui::LvglTimerGuard held_clear_timer_;
    /// When the read last sent, or the one still out, went. Main thread.
    std::chrono::steady_clock::time_point lane_read_sent_{};

    /// Reads the records once kHeldClearDelay is over. Caller holds mutex_. Main thread.
    void arm_held_clear_timer_locked();
    /// The read sent at lane_read_sent_ is in overrides_: keep or clear each record due by then.
    /// Takes mutex_, emits. Main thread.
    void settle_held_clears();

    /// A read landed: file each record on its lane, drop it from a lane whose record is gone,
    /// repaint and announce a change. Main thread.
    void adopt_lane_records(helix::ams::FilamentSlotOverrideStore* store,
                            helix::ams::FilamentSlotOverrideStore::ReadTicket ticket,
                            std::unordered_map<int, helix::ams::LaneDataRecord> records,
                            const helix::ams::FirmwareCopies& copies);

    /// Write the firmware copies that differ from @p copies, what the read just held, and delete
    /// those whose lane is empty, unstated or gone. A lane with a record or a pending edit is left
    /// alone. Main thread.
    void sync_firmware_copies(helix::ams::FilamentSlotOverrideStore& store,
                              const helix::ams::FirmwareCopies& copies);
    /// Set by the poll for the read after it: a write's own re-read never writes again, so one that
    /// fails is tried once a poll. Main thread.
    bool firmware_copies_due_ = false;

    /// Each slot's record as last read, so an unchanged read announces nothing. Main thread.
    std::unordered_map<int, nlohmann::json> lane_wire_seen_;
    /// No read of the store has landed yet. The first repaints every slot, for sources filed before
    /// it. Main thread.
    bool lane_records_unread_ = false;
    uint64_t lane_record_reads_ = 0;
    /// What an edit that moved the color said beside it.
    struct EditAwaitingEcho {
        /// The color the firmware will state for it (0xRRGGBB), snapped where the firmware snaps.
        uint32_t color_rgb = 0;
        /// Set only where the firmware states no alpha.
        std::optional<bool> translucent;
        /// Kept here because a record states no list before it has a color, so reading it back
        /// drops them.
        std::string multi_color_hexes;
        std::string color_mode;
        /// When the edit's Pending record times out. A color stated later is not its echo.
        std::chrono::steady_clock::time_point deadline;
    };
    /// By slot, the edit whose color the firmware has yet to echo. That color, in time, keeps the
    /// edit's color list and translucency; any other is another filament's and clears them. Guarded
    /// by mutex_.
    std::unordered_map<int, EditAwaitingEcho> edit_awaiting_echo_;

    /// Saves @p record, or leaves it to answer_record_save() while an edit of the slot is
    /// unanswered. Caller holds mutex_.
    void save_edited_record_locked(int slot_index, const helix::ams::FilamentSlotOverride& record);
    struct HeldSave {
        int unanswered = 0;
        bool due = false;
    };
    std::unordered_map<int, HeldSave> held_saves_; ///< by slot; guarded by mutex_
    friend class Ad5xIfsTestAccess;
    friend class HeldClearTestAccess;
    /// A read is out, and another was asked for meanwhile. Main thread.
    bool refresh_in_flight_ = false;
    bool refresh_again_ = false;
    helix::ui::LvglTimerGuard lane_record_poll_;

    enum class FilamentOp { Load, LoadMeasured, Unload, SelectSlot, ChangeTool, ParkTool };

    [[nodiscard]] bool op_moves_toolhead(FilamentOp op) const;

    /// The same for a tool change: PAUSED refuses only where filament_ops_self_home(), so a paused
    /// swap stays open where a load merely mounts a head.
    AmsError refuse_tool_change_if_printing() const;

    /// Why the action may not run now, or success.
    [[nodiscard]] AmsError device_action_refusal(const std::string& action_id) const;

    /// Any action but IDLE (ERROR and PAUSED are operations left standing), a hidden operation, a
    /// tracked device action or a claimed filament op.
    [[nodiscard]] bool operation_in_flight() const;

    /// Check and claim in one critical section, so two operations cannot both read idle.
    [[nodiscard]] AmsError claim_filament_op(FilamentOp op);
    void release_filament_op_claim();

    /// Releases the claim. Only run_filament_op() builds one.
    class FilamentOpClaim {
      public:
        FilamentOpClaim() = default;
        explicit FilamentOpClaim(AmsSubscriptionBackend* owner) : owner_(owner) {}
        ~FilamentOpClaim() {
            if (owner_ != nullptr) {
                owner_->release_filament_op_claim();
            }
        }
        FilamentOpClaim(const FilamentOpClaim&) = delete;
        FilamentOpClaim& operator=(const FilamentOpClaim&) = delete;

      private:
        AmsSubscriptionBackend* owner_ = nullptr;
    };

    /// Check, claim, then call the hook. With @p batch the hook is do_filament_batch() and @p arg
    /// is ignored. A Load with @p head goes to do_load_into_head().
    AmsError run_filament_op(FilamentOp op, int arg, const std::vector<int>* batch = nullptr,
                             std::optional<int> head = std::nullopt);

    /// From a claim until the do_* hook returns. The action is set later, inside the hook or by the
    /// firmware's next frame; this covers the time until then without holding mutex_ across the
    /// send. Guarded by mutex_.
    bool filament_op_in_flight_ = false;

    /// What a refused second operation names. Guarded by mutex_.
    AmsAction filament_op_claimed_action_ = AmsAction::IDLE;

    std::atomic<bool> tracked_run_active_{false};

    EventCallback event_callback_;
    SubscriptionGuard subscription_;

    /// Send the script of ensure_homed_then(). With the defaults it goes through the virtual
    /// execute_gcode() a test records; @p on_error with a timeout, toast or error policy of its own
    /// goes to IMoonrakerAPI directly.
    AmsError dispatch_payload(std::string gcode, helix::SharedCallback<void()> on_complete,
                              helix::SharedCallback<void(const MoonrakerError&)> on_error = nullptr,
                              uint32_t timeout_ms = IMoonrakerAPI::kAmsOperationTimeoutMs,
                              bool silent = true,
                              std::optional<bool> caller_surfaces_errors = std::nullopt,
                              bool bypass_busy_gate = false);

    /// To @p on_error, or without one log it and set the action to IDLE. Main thread, without
    /// mutex_.
    void handle_dispatch_error(const MoonrakerError& err,
                               const helix::SharedCallback<void(const MoonrakerError&)>& on_error);

    /// Tell @p on_error the connection is gone, so a caller that set an action before the send can
    /// take it back (#1720).
    AmsError
    refuse_dispatch_no_api(const helix::SharedCallback<void(const MoonrakerError&)>& on_error);
};

} // namespace helix

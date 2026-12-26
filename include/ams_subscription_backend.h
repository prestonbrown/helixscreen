// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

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

/// Base class for AMS backends that use Moonraker subscription-based status updates.
/// Extracts common lifecycle, event, and state query logic from AFC/HappyHare/ToolChanger.
///
/// Derived classes MUST implement:
///   - get_type() - return backend-specific AmsType
///   - handle_status() - parse the backend-specific status object
///   - backend_log_tag() - return log prefix like "[AMS AFC]"
///
/// Derived classes MAY override:
///   - on_started() - post-start initialization (version detection, config loading, etc.)
///   - on_stopping() - pre-stop cleanup
///   - on_stopped() - post-stop work that needs mutex_ or emits
///   - additional_start_checks() - extra preconditions before subscribing
///   - get_system_info() - if they need to build info from SlotRegistry
///   - slot_index_bound_locked() - if the valid index range is not total_slots
class AmsSubscriptionBackend : public AmsBackend {
  public:
    /// HelixScreen's full lane record holds the colors; the narrowed record
    /// beside AFC's or Happy Hare's own (holds_extras_only) does not.
    [[nodiscard]] bool stores_multi_color() const override;
    /// The narrowed record holds no colors, and no translucency unless the
    /// firmware states it, so an edit of them has no echo to wait for.
    void narrow_edit_to_echoes(helix::ams::Observation& edit) const override;
    AmsSubscriptionBackend(IMoonrakerAPI* api, helix::IMoonrakerClient* client);
    ~AmsSubscriptionBackend() override;

    // Lifecycle (final -- derived classes use hooks instead)
    AmsError start() final;
    void stop() final;
    void release_subscriptions() final;
    [[nodiscard]] bool is_running() const final;

    /// Read this backend's lane records from Moonraker and show what they hold.
    /// The one read path: it runs at connect, after each write of ours, and
    /// every kLaneRecordPollPeriod (Moonraker sends no database-change
    /// notification). One database get per poll. A read already out takes
    /// the request with it; one more read follows when it lands. Main thread.
    void refresh_lane_records();

    /// refresh_lane_records() from the next main-loop turn, for a caller that
    /// holds mutex_ (a parse that saw a tool rewrite a lane). Safe from any
    /// thread.
    void schedule_lane_refresh();

    /// A user resync re-reads the lane records.
    void request_resync() override;

    /// False from the store opening until its first read lands; a failed read
    /// leaves it false and the poll retries. A backend that never opened a
    /// store has nothing to wait for.
    [[nodiscard]] bool lane_records_ready() const override {
        return !lane_records_unread_;
    }

    /// The bypass spool's record lives among this backend's lane records, in
    /// the store open_lane_record_store() built: lane_data, or the extras
    /// namespace on a backend whose firmware owns lane_data.
    [[nodiscard]] bool holds_bypass_record() const override {
        return true;
    }
    [[nodiscard]] bool lane_records_private() const override;
    [[nodiscard]] uint64_t lane_record_reads() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return lane_record_reads_;
    }
    [[nodiscard]] std::optional<helix::ams::FilamentSlotOverride> bypass_record() const override;
    /// Written at bypass_lane_index_locked(). A record of ours left at an
    /// earlier index is deleted; a slot's record at the index is never
    /// overwritten.
    void publish_external_spool_lane(const helix::ams::FilamentSlotOverride* record) override;

    // Event system (final)
    void set_event_callback(EventCallback callback) final;

    // State queries (final)
    [[nodiscard]] AmsAction get_current_action() const final;
    void on_klipper_restarted() override;
    [[nodiscard]] int get_current_tool() const final;
    [[nodiscard]] int get_current_slot() const final;
    [[nodiscard]] bool is_filament_loaded() const final;
    [[nodiscard]] SlotInfo get_slot_info(int slot_index) const override;

    // Filament operations (final -- derived backends implement do_*)
    //
    // Non-virtual interface. The public entry point runs the print-active gate,
    // then dispatches to the backend's do_* hook. A backend cannot forget the
    // gate, because it never writes the entry point; a gate hand-written at each
    // call site is easy to miss on one backend.
    //
    // The gate is a CLAIM, not a test: run_filament_op() test-and-sets an
    // in-flight flag in the same critical section as the busy read and holds it
    // across the do_* dispatch, so exactly one op can be in flight at a time.
    // See filament_op_in_flight_ for why holding mutex_ across the busy check —
    // which is what the pre-NVI backends did — never achieved that.
    AmsError load_filament(int slot_index) final;
    AmsError load_filament_measured(int slot_index) final;
    /// Refuses, sending nothing, a @p slot_index that is neither a slot
    /// validate_slot_index() accepts nor one of the unload sentinels
    /// (kActiveHeadSlot, kExternalSpoolSlot, kClearToolheadSlot), which reach
    /// do_unload_filament() unchanged.
    AmsError unload_filament(int slot_index) final;
    AmsError select_slot(int slot_index) final;
    AmsError change_tool(int tool_number) final;

    /// Batch load/unload, through the SAME gate and claim as the per-slot ops
    /// above: one claim covers the whole batch, so a batch cannot start while
    /// any other filament op is in flight, and no per-slot op can start mid
    /// batch. Backends opt in via do_filament_batch(); everyone else inherits
    /// the base not_supported refusal.
    AmsError load_filament_batch(const std::vector<int>& slots) final;

    /// Runs a device action through do_execute_device_action(). Refuses an id
    /// get_device_actions() does not list now or lists disabled, and one it marks moves_machine
    /// while a print holds the printer (refuse_motion_if_printing(), or refuse_if_printing() for
    /// one allowed_while_paused), so no backend can skip the rule.
    AmsError execute_device_action(const std::string& action_id, const std::any& value = {}) final;

    /// execute_device_action()'s gate, then do_run_device_action().
    AmsError run_device_action(const std::string& action_id, const std::any& value,
                               DeviceActionDone on_done) final;

    [[nodiscard]] bool device_action_running() const final {
        return tracked_run_active_.load();
    }

    /// `system_info_.tool_to_slot_map`, read under mutex_. A backend whose
    /// frames fill the forward map needs no override.
    [[nodiscard]] std::vector<int> get_tool_mapping() const override;

    /// What the Lane Status Surface tag readers report for the lane
    /// tag_lane_name() names, read under mutex_.
    [[nodiscard]] std::optional<helix::lane_tags::LaneTag> lane_tag(int slot_index) const override;

    /// The IEditFollowUp run for a backend that implements it: refuses while a
    /// print holds the printer, paused included, then do_run_edit_follow_up().
    AmsError run_edit_follow_up(int slot_index, const SlotInfo& before, const SlotInfo& after);
    AmsError unload_filament_batch(const std::vector<int>& slots) final;

    /// With no operation in flight (operation_in_flight()) this sends nothing
    /// and succeeds, on every backend: each backend's cancel command is a
    /// machine command (CANCEL_PRINT, an unload, a driver unlock) that is only
    /// right while something is running. Otherwise do_cancel().
    AmsError cancel() final;

    /// Retires an ERROR this backend raised itself (fault_is_own_locked()) and
    /// sends nothing. An ERROR that mirrors a fault the firmware still reports
    /// is left standing and answered not_supported: clearing the mirror would
    /// only hide it until the next status frame raised it again.
    AmsError clear_fault(int slot_index) override;

    // Shared utilities (public for AmsState and tests)
    void emit_event(const std::string& event, const std::string& data = "");
    /// Common gating before an AMS action runs.
    /// @param requires_toolhead_motion When true, additionally run
    ///        refuse_if_printing(): always refuse while PRINTING, and refuse
    ///        while PAUSED only when paused_refuses_filament_ops() (AD5X
    ///        `_IFS_REMOVE_CURRENT_PRUTOK` runs a buried G28 that Layer 1 cannot
    ///        see; a ZR load mounts a head). Pausing to swap filament is the runout recovery
    ///        workflow, so every other backend is allowed through while paused. Pass false for
    ///        no-motion ops (eject_lane, select, unlock/recovery).
    AmsError check_preconditions(bool requires_toolhead_motion = false) const;
    virtual AmsError execute_gcode(const std::string& gcode);
    /// Same as execute_gcode(gcode), but invokes @p on_complete when the gcode
    /// command finishes (Klipper acks the script — i.e. a long macro has fully
    /// run, not merely been queued). The callback runs on the main thread,
    /// queued behind any status frame that arrived before the answer, and is
    /// dropped if the backend is destroyed first. Use this when a macro's
    /// completion is the reliable terminal signal for an operation.
    virtual AmsError execute_gcode(const std::string& gcode,
                                   helix::SharedCallback<void()> on_complete);
    /// Same as execute_gcode(gcode, on_complete), plus @p on_error for callers
    /// that hold state the failure has to unwind — an optimistic AmsAction set
    /// before the send stays set forever if nothing runs on the error path.
    /// Both callbacks run on the main thread, queued the same way. The one
    /// exception is a send refused for want of an IMoonrakerAPI: @p on_error
    /// then runs synchronously, on the caller's stack.
    ///
    /// @p silent suppresses the advisory RPC timeout's toast. Leave it true for
    /// a long macro whose completion is owned by a status signal rather than the
    /// RPC return; pass false when the RPC return is the operation's own answer.
    virtual AmsError execute_gcode(const std::string& gcode,
                                   helix::SharedCallback<void()> on_complete,
                                   helix::SharedCallback<void(const MoonrakerError&)> on_error,
                                   bool silent = true);

    /// For a script whose answer timed out: Klipper may still be running it, so
    /// the operation is not over and nothing may be queued behind it yet. Sends
    /// M400, which Klipper's gcode queue answers only after that script, and
    /// asks again for as long as that times out too. @p on_ended runs once the
    /// script is over, which says nothing of how it went; @p on_error runs when
    /// the printer went away instead. Both on the main thread. Call without
    /// holding mutex_.
    void wait_out_script(helix::SharedCallback<void()> on_ended,
                         helix::SharedCallback<void(const MoonrakerError&)> on_error);

    /// Whether the toolhead is homed. Virtual purely as a test seam: fixtures
    /// override it to exercise the homed and unhomed branches of
    /// ensure_homed_then() without a live Moonraker connection or a PrinterState.
    /// Production implementation reads the live homed_axes subject via api_.
    [[nodiscard]] virtual bool toolhead_homed() const;

    /// Query homing status and auto-home (G28) if needed before executing gcode.
    /// Returns immediately — homing and gcode execution happen asynchronously.
    /// @p on_complete (optional) fires when the final gcode command finishes
    /// (Klipper acks the script), on the main thread behind any status frame
    /// that arrived before the answer. Use when the gcode's macro completion is
    /// the terminal signal.
    /// @param on_error   Fires on G28 or payload failure. When null the failure
    ///                   is logged and the action is reset to IDLE, matching
    ///                   the historical behaviour.
    /// @param timeout_ms Payload timeout. G28 always uses kHomingTimeoutMs.
    /// @param skip_homing Dispatch the payload without homing, whatever the
    ///                   toolhead reports. For firmware macros that home
    ///                   themselves (CFS Fork variant).
    /// @param silent     Suppress REQUEST_TIMEOUT toasts on the payload. True
    ///                   matches every backend except CFS, which passes false.
    /// @param caller_surfaces_errors Whether @p on_error shows the user
    ///                   something. Unset means "derive from @p on_error";
    ///                   pass false when the callback only logs and unwinds
    ///                   state, so GcodeErrorRouter keeps the report.
    /// @param on_predispatch_error Used INSTEAD of @p on_error when the failure
    ///                   happens before the payload is sent — today that is the
    ///                   G28, plus the no-API case on the same leg. A caller
    ///                   whose @p on_error unwinds state the payload
    ///                   establishes needs this: nothing was established yet,
    ///                   so the unwind gcode is sent into a printer that will
    ///                   reject it, and Klipper broadcasts that rejection on
    ///                   the `!!` stream where GcodeErrorRouter turns it into a
    ///                   second error toast beside the real one. Null (the
    ///                   default) means "use @p on_error for both", which is
    ///                   every caller that has no such unwind.
    /// @param bypass_busy_gate Send the payload past IMoonrakerAPI's busy gate,
    ///                   which sends a discretionary script (heater, fan)
    ///                   fire-and-forget while a blocking operation runs and
    ///                   drops both callbacks. Only for a caller whose sequence
    ///                   cannot go on without the answer; every other caller
    ///                   keeps the gate.
    ///
    /// @warning Call from the main thread only — checks toolhead_homed(),
    /// which (in the production override) reads an LVGL subject.
    AmsError ensure_homed_then(
        std::string gcode, helix::SharedCallback<void()> on_complete = nullptr,
        helix::SharedCallback<void(const MoonrakerError&)> on_error = nullptr,
        uint32_t timeout_ms = IMoonrakerAPI::kAmsOperationTimeoutMs, bool skip_homing = false,
        bool silent = true, std::optional<bool> caller_surfaces_errors = std::nullopt,
        helix::SharedCallback<void(const MoonrakerError&)> on_predispatch_error = nullptr,
        bool bypass_busy_gate = false);

    /// Repaints the SlotInfo cached_slot_locked() names from its lane, under
    /// mutex_. Call without holding mutex_.
    void repaint_slot_from_lane(int slot_index) override;

    /// Under mutex_, clear_override_locked() on the slot identity_slot_locked()
    /// names, then after_override_cleared_locked(), then kEventSlotChanged. An
    /// index naming no cached slot is logged and nothing moves, unless
    /// clears_override_without_slot() says the stores are cleared anyway. A
    /// backend whose firmware keeps its own copy of the identity clears that in
    /// an override around this.
    void clear_slot_override(int slot_index) override;

  protected:
    // Hooks for derived classes

    /// What the current operation step projects to, for a backend whose action
    /// follows its step model; nullopt for one that assigns its action. Both
    /// get_current_action() and the backend's get_system_info() publish it
    /// through project_action(). Caller holds mutex_.
    [[nodiscard]] virtual std::optional<AmsAction> step_action_locked() const {
        return std::nullopt;
    }
    /// system_info_.action as published. Caller holds mutex_.
    [[nodiscard]] AmsAction published_action_locked() const {
        return project_action(system_info_.action, step_action_locked());
    }

    /// Whether @p slot_index names a position this backend has. Zero positions
    /// means none are discovered yet, which is not the caller's mistake, so it
    /// reads as not-connected rather than as a bad number. Caller holds mutex_.
    [[nodiscard]] AmsError validate_slot_index_locked(int slot_index) const;
    /// validate_slot_index_locked() for a caller that does not hold mutex_.
    [[nodiscard]] AmsError validate_slot_index(int slot_index) const;
    /// Exclusive upper bound for a valid slot index. Caller holds mutex_.
    [[nodiscard]] virtual int slot_index_bound_locked() const {
        return system_info_.total_slots;
    }

    /// The index the bypass spool's record is written at: one past the
    /// backend's lanes, so a slicer reading lane_data sees it as the next
    /// lane over. -1 while there is no index to write at (no lanes known
    /// yet). Caller holds mutex_.
    [[nodiscard]] virtual int bypass_lane_index_locked() const {
        return system_info_.total_slots > 0 ? system_info_.total_slots : -1;
    }

    /// Drop what earlier paints left on a persistent SlotInfo, so the paint
    /// that follows takes the lane's current records as its only supplier.
    ///
    /// A backend whose SlotInfo persists across frames (AD5X IFS, Happy Hare)
    /// must clear the identity fields nothing but the lane states before every
    /// paint, or a field outlives the record that stated it. The default does
    /// nothing: a backend that rebuilds its struct from each frame already
    /// satisfies apply_resolved()'s premise. Caller holds mutex_.
    virtual void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
        (void)slot_index;
        (void)slot;
    }

    /// Lay the temperatures @p slot_index's record states onto @p slot. The lane
    /// sources carry none (apply_resolved_lane()), so a backend whose firmware
    /// holds none of its own for an edit calls this wherever it paints a slot,
    /// or the next edit saves the firmware's temperatures over the picked
    /// product's. Skipped when the lane shows another material than the record
    /// names. Caller holds mutex_.
    void apply_record_temps_locked(int slot_index, SlotInfo& slot) const;

    /// The SlotInfo get_slot_info() copies for @p slot_index, or nullptr when
    /// there is none. The default reads system_info_; a backend keeping its
    /// slots in a SlotRegistry answers from that. Caller holds mutex_.
    [[nodiscard]] virtual const SlotInfo* slot_info_locked(int slot_index) const {
        return system_info_.get_slot_global(slot_index);
    }

    /// Called after subscription is established and running_ is set.
    /// Lock is NOT held. Safe to call emit_event().
    virtual void on_started() {}

    /// Called before stop() releases the subscription.
    /// Lock IS held.
    virtual void on_stopping() {}

    /// Called at the end of stop(), once mutex_ is released and the subscription
    /// is gone. Lock is NOT held: work that takes mutex_, sends gcode or calls
    /// emit_event() belongs here rather than in on_stopping().
    virtual void on_stopped() {}

    /// The SlotInfo get_slot_info() serves for @p slot_index, or nullptr when
    /// there is none to repaint. Lock IS held.
    ///
    /// A backend that paints a stored SlotInfo from the lane only while it
    /// parses a frame names it here, so a lane written from outside the backend
    /// (a person's edit, a Spoolman fetch) shows before the next frame, which an
    /// idle machine may not send for a long time. A backend that re-reads its
    /// slots on a short poll keeps the default.
    virtual SlotInfo* cached_slot_locked(int slot_index) {
        (void)slot_index;
        return nullptr;
    }

    /// The SlotInfo an override clear lands on, or nullptr when @p slot_index
    /// names none. The default reads
    /// system_info_; a backend keeping its slots in a SlotRegistry answers
    /// from that. Caller holds mutex_.
    [[nodiscard]] virtual SlotInfo* identity_slot_locked(int slot_index) {
        return system_info_.get_slot_global(slot_index);
    }

    /// clear_slot_override()'s vendor half, once clear_override_locked() has
    /// run on @p slot, still under mutex_. Default does nothing.
    virtual void after_override_cleared_locked(int slot_index, SlotInfo& slot) {
        (void)slot_index;
        (void)slot;
    }

    /// Whether clear_slot_override() still erases the stored override, resets
    /// the lane and announces the slot when identity_slot_locked() finds no
    /// SlotInfo for the index: a slot not cached yet, before the first frame or
    /// after a topology change. Default false: the clear is logged and nothing
    /// moves. A BackendTraits field.
    [[nodiscard]] bool clears_override_without_slot() const {
        return traits().clears_override_without_slot;
    }

    /// Extra checks before subscribing (e.g., ToolChanger requires tools discovered).
    /// Return error to abort start. Lock IS held.
    virtual AmsError additional_start_checks() {
        return AmsErrorHelper::success();
    }

    /// Unwrap a notify_status_update frame (`{"params": [{status}, eventtime]}`),
    /// fold its tag reader objects into lane_tag(), and hand its status object to
    /// handle_status(). Any other shape is ignored.
    void handle_status_update(const nlohmann::json& notification);
    /// Same, for a frame that came in at @p arrived on the local monotonic clock.
    void handle_status_update(const nlohmann::json& notification,
                              helix::ReactorClock::LocalClock::time_point arrived);

    /// Klipper's eventtime (reactor clock, seconds) of the frame handle_status()
    /// is reading; 0 for a frame that carries none, such as the subscription's
    /// first snapshot.
    double status_eventtime_ = 0.0;

    /// Klipper's reactor clock read locally, measured from every frame's eventtime as
    /// it arrives, so a deadline Klipper publishes (a dryer's end, a pause's heater
    /// off) counts down between frames. Guarded by mutex_.
    helix::ReactorClock reactor_clock_;
    /// The local monotonic clock reactor_clock_ reads. start() hands a copy to the
    /// WebSocket callback, which stamps each frame's arrival with it, so a test
    /// replaces it before start().
    std::function<helix::ReactorClock::LocalClock::time_point()> local_clock_ = [] {
        return helix::ReactorClock::LocalClock::now();
    };
    /// Seconds from now until reactor time @p deadline (negative once passed); caller
    /// holds mutex_.
    [[nodiscard]] std::optional<double>
    reactor_seconds_until_locked(std::optional<double> deadline) const {
        return reactor_clock_.seconds_until(deadline, local_clock_());
    }

    /// Parse one status object, `{<object_name>: <fields>, ...}`, as a notify
    /// frame or a printer.objects.query result carries it. Runs on the main
    /// thread.
    virtual void handle_status(const nlohmann::json& status) = 0;

    /// Return log tag like "[AMS AFC]" for log messages.
    virtual const char* backend_log_tag() const = 0;

    // Filament operation hooks

    /// Backend implementation of the matching public operation. Reached only
    /// after the gate has passed, so these must NOT call check_preconditions()
    /// or refuse_if_printing() again — one authority, in the base.
    ///
    /// Called WITHOUT mutex_ held, and with the in-flight claim held for the
    /// whole call. Take mutex_ for the state you need; do not hold it across the
    /// gcode send. A hook must not re-enter a PUBLIC filament op on the same
    /// backend — it would be refused by its own claim. Forward to the sibling
    /// do_* instead, which is what the delegating backends already do.
    ///
    /// When one op is really another (ACE loads to select, a Snapmaker select
    /// IS a tool change), forward to the sibling do_* rather than the public
    /// entry point, so the gate runs once.
    virtual AmsError do_load_filament(int slot_index) = 0;
    /// Default refuses: a backend opts in with supports_measured_load().
    virtual AmsError do_load_filament_measured(int slot_index) {
        (void)slot_index;
        return AmsErrorHelper::not_supported("Measured load");
    }
    virtual AmsError do_unload_filament(int slot_index) = 0;
    virtual AmsError do_select_slot(int slot_index) = 0;
    virtual AmsError do_change_tool(int tool_number) = 0;
    /// The IToolPark run for a backend that implements it: not_supported()
    /// unless @p supported, then through the same gate and claim as the per-slot
    /// ops, since parking moves the toolhead, to do_park_active_tool().
    AmsError run_park_active_tool(bool supported);

    /// Backend implementation of run_park_active_tool(), same contract as the
    /// hooks above. Default refuses.
    virtual AmsError do_park_active_tool() {
        return AmsErrorHelper::not_supported("Tool park");
    }

    /// Backend implementation of a batch load (@p load true) or unload, reached
    /// only after the gate has passed — same contract as the per-slot do_*
    /// hooks above. Default refuses: a backend that has not opted in answers
    /// not_supported even through the shared gate.
    virtual AmsError do_filament_batch(const std::vector<int>& slots, bool load) {
        (void)slots;
        (void)load;
        return AmsErrorHelper::not_supported("Batch filament ops");
    }

    /// Backend implementation of cancel(), reached only while
    /// operation_in_flight() holds. Called WITHOUT mutex_ held, on the main
    /// thread; take mutex_ for the state you need and not across the send.
    virtual AmsError do_cancel() = 0;

    /// Does a slot SELECT move the toolhead on this backend?
    ///
    /// Load, unload and tool change are toolhead motion on every backend and are
    /// not negotiable — see op_moves_toolhead(). select_slot is the one
    /// genuinely per-backend answer, and re-deciding it once per backend is how
    /// it gets got wrong: Happy Hare's MMU_SELECT drives the gate selector and
    /// never touches the carriage, while on a Snapmaker U1 a slot select IS a
    /// physical tool change (do_select_slot forwards to do_change_tool, which
    /// emits `T{n}`). Set the BackendTraits field when yours moves the toolhead.
    ///
    /// This can only ADD motion, never remove it. There is deliberately no hook
    /// for declaring an operation gate-free.
    [[nodiscard]] bool select_slot_moves_toolhead() const {
        return traits().select_slot_moves_toolhead;
    }

    /// Which gate the public filament operations run. Neither value means
    /// "no gate" — the print-active refusal applies either way.
    enum class FilamentOpGate {
        /// check_preconditions(): backend started, AMS not busy, and — for a
        /// toolhead-motion op — no print owning the toolhead.
        Standard,
        /// refuse_if_printing() only, skipping the running_/busy half. For a
        /// backend that does not drive its filament ops off those at all; see
        /// AmsBackendQidi, which has never consulted them.
        PrintActiveOnly,
    };
    [[nodiscard]] virtual FilamentOpGate filament_op_gate() const {
        return FilamentOpGate::Standard;
    }

    /// Refuse a toolhead-motion filament op while a print owns the toolhead.
    ///
    /// Returns AmsErrorHelper::print_active() (with a spdlog::warn) when the
    /// print-job state is PRINTING, or when it is PAUSED **and**
    /// paused_refuses_filament_ops() is true. A PAUSED job on a backend whose ops
    /// neither home nor mount a head is allowed through — pause-then-swap is the runout /
    /// colour-change recovery workflow, and Layer 1
    /// (helix::api::reject_homing_during_active_print) still refuses any
    /// app-emitted G28 in that state. Success when api_ is null (unit tests /
    /// cold-boot: print state is unknown, don't block).
    ///
    /// Exposed to derived backends that gate motion ops WITHOUT the running_/busy
    /// checks in check_preconditions() (e.g. QIDI Box).
    ///
    /// @param paused_blocks Refuse a PAUSED job too, on a backend that would
    ///        otherwise allow it: for an op that leaves nothing on the carriage,
    ///        which the job cannot resume without.
    AmsError refuse_if_printing(bool paused_blocks = false) const;

    /// refuse_if_printing() for a LOAD: print_blocks_filament_load() is the rule,
    /// so a paused job on a backend whose buried home is skipped once homed
    /// (self_home_skipped_when_homed()) loads when toolhead_homed() reads "xyz"
    /// and the load unloads nothing first (load_unloads_toolhead_now()).
    AmsError refuse_load_if_printing() const;

    /// refuse_if_printing() for a TOOL CHANGE: PAUSED refuses only where
    /// filament_ops_self_home(). A backend whose loads mount a head
    /// (filament_ops_mount_head()) runs no home in a plain swap, so the
    /// paused-swap recovery stays open to it.
    AmsError refuse_tool_change_if_printing() const;

    /// Refuse anything that moves the printer while a print holds it, paused or
    /// not: what a `moves_machine` control greys for. AmsErrorHelper::busy_with_print()
    /// when refused; success when api_ is null (print state unknown).
    AmsError refuse_motion_if_printing() const;

    /// A print holds the printer, paused included: the predicate
    /// refuse_motion_if_printing() refuses on. False without an API (print
    /// state unknown). Virtual so tests can print without a printer.
    [[nodiscard]] virtual bool print_holds_printer() const;

    /// Send an Endless Spool on/off command. A rejection Klipper reports after
    /// the send emits kEventEndlessSpoolRefused, so a switch the user flipped
    /// returns to the backend's state. @p on_sent runs once Klipper has run it.
    AmsError send_endless_spool_switch(const std::string& gcode,
                                       std::function<void()> on_sent = {});

    /// Backend implementation of execute_device_action(), reached only after the
    /// moves_machine gate has passed. Default refuses.
    virtual AmsError do_execute_device_action(const std::string& action_id, const std::any& value) {
        (void)value;
        return AmsErrorHelper::not_supported("Device action " + action_id);
    }

    /// Backend implementation of run_device_action(), reached only after the same
    /// gate. Default runs do_execute_device_action() and, when that succeeds,
    /// reports success through @p on_done at once.
    virtual AmsError do_run_device_action(const std::string& action_id, const std::any& value,
                                          DeviceActionDone on_done);

    /// Backend implementation of run_edit_follow_up(), reached only when no
    /// print holds the printer. Default refuses.
    virtual AmsError do_run_edit_follow_up(int slot_index, const SlotInfo& before,
                                           const SlotInfo& after) {
        (void)slot_index;
        (void)before;
        (void)after;
        return AmsErrorHelper::not_supported("Edit follow-up");
    }

    /// The mapping verb of a backend that has none: can_set_tool_mapping()'s
    /// verdict is the whole answer, nothing is sent. A backend with a verb
    /// overrides this.
    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override;

    /// Mark a tracked device action as sent; false when one already is. A
    /// backend whose do_run_device_action() answers later calls this before
    /// the send and end_tracked_run() on both of its answers and on a failed
    /// send.
    [[nodiscard]] bool begin_tracked_run();
    void end_tracked_run();

    /// Why @p action_id may not run now (not listed, listed disabled, moving
    /// the machine while a print holds it or while a tracked run is in flight),
    /// or success when it may.
    [[nodiscard]] AmsError device_action_refusal(const std::string& action_id) const;

    /// Build the store for this backend's lane records (lane_data, or the
    /// extras namespace on a backend whose firmware owns lane_data) and read
    /// it. Every write through the store is followed by a refresh. Takes
    /// mutex_; call without it.
    void open_lane_record_store(std::string backend_id,
                                std::string ns = helix::ams::kLaneDataNamespace);

    /// Set up a freshly built lane record store before its first read, for a
    /// backend whose store holds more than the default. Caller holds mutex_.
    virtual void configure_lane_record_store_locked(helix::ams::FilamentSlotOverrideStore& store) {
        (void)store;
    }

    /// A read of the lane records landed, and overrides_ now holds it. Runs
    /// under mutex_, before the lanes are filed and the slots repainted, for a
    /// backend that keeps state derived from the records (a fingerprint
    /// baseline, a seated lane).
    virtual void on_lane_records_read_locked() {}

    /// Whether the current ERROR is one this backend raised from its own
    /// judgement, which clear_fault() may retire. Runs under mutex_.
    [[nodiscard]] virtual bool fault_is_own_locked() const {
        return false;
    }

    /// clear_fault() retired this backend's ERROR. Runs under mutex_, for a
    /// backend that keeps state behind the fault (CFS's phase verdict).
    virtual void on_fault_cleared_locked() {}

    /// Read the lane records again and repaint every slot from the reply,
    /// for a backend whose reading of the records changed (it learned what
    /// they describe). Main thread.
    void reread_lane_records();

    /// False while another source states this backend's per-slot identity and
    /// its lane records describe something else (OpenAMS with openams_spoolman,
    /// whose lane_data is per tool): a read is then kept for the writer rule
    /// but not filed onto the lanes.
    [[nodiscard]] virtual bool lane_records_describe_slots() const {
        return true;
    }

    /// Whether a lane nobody edited gets a firmware copy in lane_data
    /// (sync_firmware_copies()): for a backend whose firmware reads a spool's
    /// material and color, and publishes no lane_data itself.
    [[nodiscard]] virtual bool publishes_firmware_copies() const {
        return false;
    }
    /// The material and color the firmware last stated for @p slot_index, before
    /// any record outranked them, less what the firmware filled in by itself.
    /// Stated without a material, the slot has no copy; nullopt while the
    /// firmware has stated nothing this session leaves one standing. Caller
    /// holds mutex_.
    [[nodiscard]] virtual std::optional<helix::ams::Observation>
    firmware_identity_locked(int /*slot_index*/) const {
        return std::nullopt;
    }

    /// Read the backend's own plain keys (FilamentSlotOverrideStore::
    /// load_key_async()) beside the lane records, on every refresh and poll.
    /// Main thread, without mutex_.
    virtual void refresh_backend_keys(helix::ams::FilamentSlotOverrideStore& store) {
        (void)store;
    }

    /// Take off a lane record's reading the fields this backend's firmware
    /// holds, so the record cannot fill a field the firmware states as unset.
    /// The default keeps every field: one the firmware states outranks the
    /// record anyway. Main thread.
    virtual void drop_firmware_held_fields(helix::ams::Observation& record) const {
        (void)record;
    }

    /// Reconcile a lane's Firmware observation against a newly loaded @p record
    /// before @p record is ingested (not holding mutex_). Backends whose
    /// Firmware observation yields specific fields once a record states them
    /// retract those fields here so the record takes effect immediately instead
    /// of waiting for the next firmware status frame.
    virtual void reconcile_firmware_for_record(int slot_index,
                                               const helix::ams::Observation& record) {
        (void)slot_index;
        (void)record;
    }

    /// Stage @p info as @p slot_index's record (stage_user_override(), with
    /// @p material in place of info.material) and save it. Caller holds mutex_.
    void persist_user_record_locked(int slot_index, const SlotInfo& info);
    void persist_user_record_locked(int slot_index, const SlotInfo& info,
                                    const std::string& material);

    /// persist_user_record_locked() for a backend whose firmware holds the
    /// lane's colour and material. Those two reach the firmware through the
    /// edit's own command, so the record keeps the ones it already carries
    /// (what mirror_firmware_identity_locked() last copied from the firmware)
    /// and never states a value the firmware has not taken. Translucency is
    /// kept the same way only where firmware_states_translucency(); elsewhere
    /// the firmware never echoes it, so the record takes the edit's, and an
    /// edit that also moves the colour keeps it through that colour's echo.
    /// Caller holds mutex_.
    void persist_record_beside_firmware_locked(int slot_index, const SlotInfo& info);

    /// Whether this backend's firmware keeps a filament's alpha beside its
    /// colour and states it back (passing it to mirror_firmware_identity_locked()).
    [[nodiscard]] virtual bool firmware_states_translucency() const {
        return false;
    }

    /// loaded = false on @p slot_index's record, its identity cleared unless
    /// @p keep_identity, saved. Nothing without a record. Takes mutex_.
    void lane_emptied(int slot_index, bool keep_identity) override;
    /// Forget an edit on @p slot_index still waiting for its echo: its spool
    /// left. Takes mutex_.
    void forget_edit_awaiting_echo(int slot_index);

    /// Copy the firmware's colour and material for @p slot_index into its
    /// record and save it, for the lane_data readers (OrcaSlicer, another
    /// HelixScreen) on a backend where HelixScreen writes lane_data. Nothing
    /// is copied before the first record read lands (a save then would replace
    /// the stored record with a bare one), nor into a record another writer
    /// owns, nor into a private store. @p translucent is the firmware's alpha,
    /// for a firmware that states one beside the color. True when the record
    /// changed. Caller holds mutex_.
    bool mirror_firmware_identity_locked(int slot_index, uint32_t color,
                                         const std::string& material,
                                         std::optional<bool> translucent = std::nullopt);

    /// An edit's pending colour, material and weights, restated as the
    /// firmware will store them (@p material normalized, @p color snapped, the
    /// weights rounded), so the edit stands until those echo rather than for
    /// the whole pending timeout. Only a field the pending edit holds, and
    /// holds differently, is restated. Takes mutex_ when @p color is given.
    void restate_pending_as_stored(int slot_index, std::optional<uint32_t> color,
                                   const std::string& material,
                                   std::optional<float> remaining_weight_g = std::nullopt,
                                   std::optional<float> total_weight_g = std::nullopt);
    /// The two answers to a firmware write of a person's edit, for
    /// execute_gcode(): once Klipper has run it, or nothing answered and it may
    /// still, @p recorded is saved as @p slot_index's lane record; if Klipper
    /// rejects it, nothing is saved,
    /// the lane's pending edit is withdrawn with Klipper's message (the editor
    /// reports it) and the slot is repainted. Both run on the main thread
    /// without mutex_, as execute_gcode() delivers them.
    ///
    /// A Clear that arrives while such a write is out waits for it
    /// (defer_clear_to_firmware_write()): Klipper's OK erases the record in
    /// place of saving @p recorded, and a rejection keeps the record.
    [[nodiscard]] helix::SharedCallback<void()> record_once_written(int slot_index,
                                                                    SlotInfo recorded);
    [[nodiscard]] helix::SharedCallback<void(const MoonrakerError&)>
    withdraw_edit_if_rejected(int slot_index);
    /// True when @p slot_index has a firmware write from record_once_written()
    /// out: the record's erase then waits for Klipper's answer, and the caller
    /// erases nothing now. Takes mutex_.
    [[nodiscard]] bool defer_clear_to_firmware_write(int slot_index);

    /// For an edit whose record is saved ahead of the firmware write, because
    /// the record also holds what the firmware takes no part of: names the edit
    /// to undo_edit() when the printer refuses it. Its answer is out for as long
    /// as a callback holds this.
    struct EditUndo {
        int slot_index = -1;
        /// Puts back what the backend itself moved for the edit. Main thread.
        std::function<void()> also_undo;
        /// The edit wrote the lane record. False leaves the record alone on the way back: it
        /// may describe something else (openams_spoolman keeps lane_data per tool).
        bool recorded = true;
    };
    /// Keeps the lane as it is before the edit. Call before @p edited touches
    /// @p shown or the record, also for an edit that turns out to send nothing:
    /// a refused earlier one is then undone without it. Caller holds mutex_.
    [[nodiscard]] std::shared_ptr<EditUndo>
    begin_edit_undo_locked(int slot_index, const SlotInfo& shown, const SlotInfo& edited);
    /// One edit of a lane: the lane as it was before it.
    struct EditSnapshot {
        std::weak_ptr<EditUndo> answer;
        SlotInfo shown;
        /// The weight the edit left on the lane; a print meters it down from there.
        float edited_weight_g = -1.0f;
        std::optional<helix::ams::FilamentSlotOverride> record;
        std::optional<helix::ams::Observation> spoolman;
    };
    /// A refused edit, to take off a state of its lane that has it: every field
    /// goes back to what it was before the edit, except what a later edit moved.
    struct RefusedEdit {
        EditSnapshot before;
        /// The lane as the next edit found it; unset when there was none.
        std::optional<EditSnapshot> next;
        /// A later edit stated its own weight.
        bool reweighed = false;
        void take_off(SlotInfo& shown,
                      std::optional<helix::ams::FilamentSlotOverride>& record) const;
    };
    /// Takes @p undo's edit off what every later edit of the lane goes back to.
    /// Unset when the lane itself has to stay: the edit is settled already, or a
    /// later one is still unanswered and its refusal goes back past both.
    /// Caller holds mutex_.
    [[nodiscard]] std::optional<RefusedEdit>
    settle_refused_edit_locked(const std::shared_ptr<EditUndo>& undo);
    /// What a lane weighing @p before_g goes back to when an edit to @p edited_g is
    /// refused and a print has metered it down to @p live_g since: less what was used.
    [[nodiscard]] static float undone_weight(float before_g, float edited_g, float live_g);
    /// Puts the lane, its record and its spool back as @p undo has them,
    /// withdraws the pending edit with @p reason and repaints, less what later
    /// edits changed (settle_refused_edit_locked()). Main thread, without mutex_.
    void undo_edit(const std::shared_ptr<EditUndo>& undo, const std::string& reason);
    /// An edit of @p slot_index was sent and nothing has answered it yet. Caller holds mutex_.
    [[nodiscard]] bool edit_answer_out_locked(int slot_index) const;
    /// The error answer to the edit's firmware write: undo_edit(), except when
    /// nothing answered and Klipper may still run the write.
    [[nodiscard]] helix::SharedCallback<void(const MoonrakerError&)>
    undo_edit_if_rejected(std::shared_ptr<EditUndo> undo, std::function<void()> also_undo = {});

  public:
    [[nodiscard]] bool firmware_edit_out(int slot_index) override;

  protected:
    /// Save @p slot_index's staged record. A failure is reported to the user
    /// and withdraws the lane's pending edit. Takes mutex_; call without it.
    void persist_override(int slot_index, const char* noun = "Override");

    /// The meter's reading on the live slot (the lane already holds it as
    /// Metered), then persist_slot_weight() when @p persist. Takes mutex_.
    void update_slot_weight_impl(int slot_index, float remaining_weight_g, float total_weight_g,
                                 bool persist) override;

    /// The store half of persist_slot_weight() and persist_external_identity():
    /// the slot's record takes the weight or the linked spool's details, and is
    /// saved. A backend that also writes a weight to firmware overrides them.
    void persist_slot_weight(int slot_index, float remaining_weight_g,
                             float total_weight_g) override;
    void persist_external_identity_impl(int slot_index,
                                        const helix::ams::Observation& spoolman) override;

    /// Clear @p slot_index's user override from every store holding it: the
    /// in-memory map, the lane's records and the persisted record. @p slot, when non-null, also
    /// loses all but kept_on_clear(). Caller holds mutex_.
    void clear_override_locked(int slot_index, SlotInfo* slot);

    /// Keep for take_dropped_local_links() the registry spool @p slot_index's record names,
    /// if any. Every path that takes a link off a record without an edit calls it first.
    /// Caller holds mutex_.
    void note_local_link_dropped_locked(int slot_index);

    /// The filament fields a clear leaves on the slot because this backend's
    /// firmware states them. Everything else a user override supplies is
    /// blanked at once, so a clear shows in the very next get_slot_info().
    [[nodiscard]] virtual helix::ams::KeptOnClear kept_on_clear() const {
        return {};
    }

    // Protected state for derived classes
    IMoonrakerAPI* api_;
    helix::IMoonrakerClient* client_;
    mutable std::mutex mutex_;
    AmsSystemInfo system_info_;
    /// Every tag reader's live state, by source. Guarded by mutex_.
    helix::lane_tags::Board lane_tags_;
    std::atomic<bool> running_{false};

    /// Lifetime guard for async callback safety. Tokens captured in the
    /// subscription lambda are expired when the backend is destroyed, preventing
    /// use-after-free when WebSocket dispatch races with clear_backends() (#621).
    helix::AsyncLifetimeGuard lifetime_;

    /// The user's per-slot overrides and the Moonraker-DB store that persists
    /// them, keyed by global slot index. Null store until the backend builds
    /// it (it needs api_). Both under mutex_.
    std::unique_ptr<helix::ams::FilamentSlotOverrideStore> override_store_;
    std::unordered_map<int, helix::ams::FilamentSlotOverride> overrides_;

    /// Wakes every debounce worker the moment the backend is destroyed. Each
    /// debounce sleeps on a fast-lane worker, and a backend that is gone has
    /// nothing left for the worker to do, so it hands the lane back at once.
    /// Shared with the workers, which outlive the backend.
    struct DebounceCancel {
        std::mutex mutex;
        std::condition_variable cv;
        bool cancelled = false;
    };
    std::shared_ptr<DebounceCancel> debounce_cancel_ = std::make_shared<DebounceCancel>();
    /// BG THREAD: sleep @p window on a debounce worker. False when the backend
    /// was destroyed first, and the worker must return without touching it.
    static bool debounce_wait(const std::shared_ptr<DebounceCancel>& cancel,
                              std::chrono::milliseconds window);

  protected:
    /// The poll: withdraw expired pending edits, then refresh. Main thread.
    void poll_lane_records();

    /// @p slot_index's record as last read, before the extras narrowing, or
    /// nullptr when no read held one. Main thread.
    [[nodiscard]] const nlohmann::json* lane_record_wire(int slot_index) const {
        const auto it = lane_wire_seen_.find(slot_index);
        return it == lane_wire_seen_.end() ? nullptr : &it->second;
    }

  private:
    /// How often the lane records are read while the backend runs.
    static constexpr std::chrono::seconds kLaneRecordPollPeriod{10};

    /// A read of what refresh_lane_records() asked for landed: file every
    /// record as the lane's Record source, drop it from a lane whose record is
    /// gone, repaint, and announce a change. Main thread.
    void adopt_lane_records(helix::ams::FilamentSlotOverrideStore* store,
                            helix::ams::FilamentSlotOverrideStore::ReadTicket ticket,
                            std::unordered_map<int, helix::ams::LaneDataRecord> records,
                            const helix::ams::FirmwareCopies& copies);

    /// Bring the firmware copies in line with what the firmware states: write
    /// the one that differs from @p copies (what the read just held), delete the
    /// one whose lane is empty, unstated or gone. A lane with a record of its
    /// own or an edit under way is left alone. Main thread.
    void sync_firmware_copies(helix::ams::FilamentSlotOverrideStore& store,
                              const helix::ams::FirmwareCopies& copies);
    /// Set by the poll, taken by the read that lands after it: a write's own
    /// re-read never writes again, so a failing write is tried once a poll.
    /// Main thread.
    bool firmware_copies_due_ = false;

    /// Each slot's record as last read, so an unchanged read announces nothing.
    /// Main thread.
    std::unordered_map<int, nlohmann::json> lane_wire_seen_;
    /// The store's first read has not landed yet; it repaints every slot,
    /// since sources filed before it (a Spoolman fetch) were never painted.
    /// Main thread.
    bool lane_records_unread_ = false;
    /// Reads filed since the store opened (lane_record_reads()).
    uint64_t lane_record_reads_ = 0;
    /// What an edit that moved the color said beside it.
    struct EditAwaitingEcho {
        /// The color the firmware will state for the edit (0xRRGGBB): the
        /// edit's own, or where the firmware snaps colors, the snapped one.
        uint32_t color_rgb = 0;
        /// Set only where the firmware states no alpha of its own.
        std::optional<bool> translucent;
        /// The color list and its mode. Held here because a record states no
        /// list before it has a color, so a read of it back drops them.
        std::string multi_color_hexes;
        std::string color_mode;
        /// When the edit's Pending record times out. A color stated later is
        /// not its echo, whether the write failed, was never sent or got lost.
        std::chrono::steady_clock::time_point deadline;
    };
    /// Per slot, the edit whose color the firmware has yet to echo. Only that
    /// color, stated before the deadline, is the echo, and it keeps the edit's
    /// color list and translucency; any other color is another filament's, or a
    /// reading from before the edit, and clears them. Guarded by mutex_.
    std::unordered_map<int, EditAwaitingEcho> edit_awaiting_echo_;
    friend class Ad5xIfsTestAccess;
    /// One firmware write from record_once_written(): what it saves, and whether
    /// a Clear waits on it.
    struct FirmwareEditFate {
        SlotInfo recorded;
        bool clear_after = false;
    };
    /// Saves @p fate's record, or runs the Clear waiting on it. Takes mutex_.
    void record_firmware_edit(int slot_index, const std::shared_ptr<FirmwareEditFate>& fate);
    /// The latest such write per slot, alive while its callbacks are. Guarded
    /// by mutex_.
    std::unordered_map<int, std::weak_ptr<FirmwareEditFate>> firmware_edits_out_;
    /// Per slot, oldest first, from the oldest edit still unanswered on. Guarded
    /// by mutex_.
    std::unordered_map<int, std::vector<EditSnapshot>> edit_undos_;
    /// A read is out, and another was asked for while it was. Main thread.
    bool refresh_in_flight_ = false;
    bool refresh_again_ = false;
    /// The poll timer; cancelled in stop() and by the guard's destructor.
    helix::ui::LvglTimerGuard lane_record_poll_;

    /// The gated operations, so motion can be classified per METHOD in one
    /// place instead of per backend at every call site.
    enum class FilamentOp { Load, LoadMeasured, Unload, SelectSlot, ChangeTool, ParkTool };

    /// Motion classification, stated ONCE for every backend.
    [[nodiscard]] bool op_moves_toolhead(FilamentOp op) const;

    /// The started/busy half of check_preconditions(), with no locking of its
    /// own. check_preconditions() keeps its historical no-internal-lock contract
    /// because roughly half its ~15 callers already hold mutex_ when they call
    /// it (AFC eject_lane/reset/enable_bypass, AD5X eject_lane, ...) and would
    /// self-deadlock on a non-recursive re-acquire. claim_filament_op() calls
    /// this WITH mutex_ held, which is what makes the gate's read of
    /// system_info_.action race-free on the filament-op path.
    [[nodiscard]] AmsError state_preconditions_unlocked() const;

    /// cancel()'s question: an action other than IDLE (ERROR and PAUSED
    /// included: each is an operation left standing), system_info_.hidden_operation,
    /// a tracked device action, or a filament op holding its claim.
    [[nodiscard]] bool operation_in_flight() const;

    /// Test-and-set the in-flight claim, in the SAME critical section as the
    /// started/busy read it has to be atomic with. Returns the refusal when the
    /// claim is denied; on success the caller owns the claim and must release it
    /// (run_filament_op() does so via FilamentOpClaim).
    [[nodiscard]] AmsError claim_filament_op(FilamentOp op, bool check_state);
    void release_filament_op_claim();

    /// RAII release for claim_filament_op(). Only run_filament_op() builds one,
    /// so a backend cannot hold, leak, or skip the claim.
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

    /// Gate, claim, then dispatch. The public entry points are one line
    /// each on top of this, so there is exactly one place the gate can run.
    /// @param batch When non-null, dispatch goes to do_filament_batch() instead
    ///        of the per-slot hook; @p arg is ignored. Only the batch entry
    ///        points pass it, and they pass FilamentOp::Load / Unload.
    AmsError run_filament_op(FilamentOp op, int arg, const std::vector<int>* batch = nullptr);

    /// True from the instant a filament op wins the gate until its do_* hook
    /// returns. Guarded by mutex_.
    ///
    /// This is what makes the gate a claim rather than a test. The state the
    /// gate reads — system_info_.action — is NOT set by the op itself: every
    /// backend that publishes an optimistic action does it inside the do_* hook,
    /// in a LATER critical section (AFC/ToolChanger begin_dispatch_locked, ACE,
    /// CFS, AD5X), and Happy Hare, Snapmaker and QIDI never set it at all and
    /// wait for firmware to echo. So "check busy, then act" is two steps with a
    /// window between them, and holding mutex_ across the check does not close
    /// it, because the write that closes it happens after the lock is dropped.
    /// The claim closes the check→dispatch half of that window outright, for
    /// every backend, without extending mutex_ across the gcode send.
    bool filament_op_in_flight_ = false;

    /// The action the in-flight op stands for, so a refused second op names it
    /// the same way an AMS-reported busy state would.
    AmsAction filament_op_claimed_action_ = AmsAction::IDLE;

    /// A tracked device action is on the printer (begin_tracked_run()).
    std::atomic<bool> tracked_run_active_{false};

    EventCallback event_callback_;
    SubscriptionGuard subscription_;

    /// Send the payload gcode, honouring the 1-arg/2-arg execute_gcode split.
    /// ~20 test fixtures override ONLY the 1-arg form; calling the 2-arg form
    /// with a null callback would fall through to the base and stop capturing.
    ///
    /// When @p on_error, @p timeout_ms, and @p silent are all left at their
    /// ensure_homed_then() defaults, dispatch stays on the same two virtuals
    /// referenced above — required for fixture compatibility. Any non-default
    /// combination needs a live @p api_: it talks to IMoonrakerAPI directly (the
    /// hardcoded virtuals can't carry a caller's own error/timeout/toast
    /// policy). On every path @p on_complete
    /// runs on the main thread, queued behind any status frame that arrived
    /// before the answer, and so does @p on_error once the send went out.
    ///
    /// @param caller_surfaces_errors Whether @p on_error shows the user
    ///        something. Left unset it is derived from @p on_error being
    ///        non-null, which is right for the callers that pass none. Set it
    ///        explicitly to false when the callback exists but only logs and
    ///        unwinds state — see include/rpc_error_policy.h.
    /// @param bypass_busy_gate See ensure_homed_then(). With a live @p api_ it
    ///        takes the direct path, since the virtuals carry no such flag.
    AmsError dispatch_payload(std::string gcode, helix::SharedCallback<void()> on_complete,
                              helix::SharedCallback<void(const MoonrakerError&)> on_error = nullptr,
                              uint32_t timeout_ms = IMoonrakerAPI::kAmsOperationTimeoutMs,
                              bool silent = true,
                              std::optional<bool> caller_surfaces_errors = std::nullopt,
                              bool bypass_busy_gate = false);

    /// Report a gcode failure through @p on_error when set, else fall back to
    /// the historical behaviour: log at error level and reset the action to
    /// IDLE. Callers on a background thread must already have marshalled to
    /// main (see dispatch_payload()/ensure_homed_then()'s token.defer() calls)
    /// before reaching this -- it touches system_info_ under mutex_ directly.
    void handle_dispatch_error(const MoonrakerError& err,
                               const helix::SharedCallback<void(const MoonrakerError&)>& on_error);

    /// The dispatch leg every sender shares when there is no IMoonrakerAPI to
    /// send through: deliver the same CONNECTION_LOST the wire would have
    /// reported to @p on_error, and tell the caller the send was refused. A
    /// caller that set an optimistic AmsAction before dispatching unwinds it
    /// in on_error, so skipping the callback strands the action forever
    /// (prestonbrown/helixscreen#1720).
    AmsError
    refuse_dispatch_no_api(const helix::SharedCallback<void(const MoonrakerError&)>& on_error);
};

} // namespace helix

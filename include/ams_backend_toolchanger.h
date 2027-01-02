// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_engine_backend.h"
#include "ams_feeder_control.h"
#include "ams_lane_empty_settle.h"
#include "ams_loaded_lane_key.h"
#include "ams_own_tool_numbers.h"
#include "ams_step_model.h"
#include "ams_tool_park.h"
#include "cleanup_hold.h"
#include "core/timer_guard.h"
#include "filament_slot_override_store.h"
#include "mount_feed_sequence.h"
#include "notice.h"
#include "toolchanger_addon.h"
#include "toolchanger_fw_load.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace helix {

class ToolChangerTestAccess;

/// Physical toolheads swapped on one carriage, by viesturz/klipper-toolchanger or by a machine's
/// own commands. A slot is a whole toolhead with its extruder, so the topology is PARALLEL and
/// there is no bypass. The objects and commands: docs/devel/FILAMENT_BACKEND_TOOLCHANGER.md.
class AmsBackendToolChanger : public AmsEngineBackend,
                              public helix::IFeederControl,
                              public helix::IStepOperation,
                              public helix::IToolPark,
                              public helix::ILaneEmptySettle,
                              public helix::IOwnToolNumbers,
                              public helix::ILoadedLaneKey {
  public:
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::IFeederControl>()) {
            return static_cast<helix::IFeederControl*>(this);
        }
        if (tag == helix::type_tag<helix::IStepOperation>()) {
            return static_cast<helix::IStepOperation*>(this);
        }
        if (tag == helix::type_tag<helix::IToolPark>()) {
            return static_cast<helix::IToolPark*>(this);
        }
        if (tag == helix::type_tag<helix::ILaneEmptySettle>()) {
            return static_cast<helix::ILaneEmptySettle*>(this);
        }
        if (tag == helix::type_tag<helix::IOwnToolNumbers>()) {
            return static_cast<helix::IOwnToolNumbers*>(this);
        }
        if (tag == helix::type_tag<helix::ILoadedLaneKey>()) {
            return static_cast<helix::ILoadedLaneKey*>(this);
        }
        return AmsEngineBackend::capability(tag);
    }

    /// Call set_discovered_tools() or set_discovery() before start().
    AmsBackendToolChanger(IMoonrakerAPI* api, helix::IMoonrakerClient* client);

    /// The tools by name ("T0", "T1"), from printer.objects.list. Before start().
    void set_discovered_tools(std::vector<std::string> tool_names);

    /// The tool's name, which the toolchanger status names as `tool`.
    [[nodiscard]] std::string loaded_lane_key(int slot, int tool) const override;

    /// Each tool's configured number, keyed by lowercased tool name (from
    /// PrinterDiscovery::configured_tool_numbers()). A mapping reset returns
    /// every tool to it.
    void set_configured_tool_numbers(std::unordered_map<std::string, int> numbers);

    /// The tool's configured number, else the one the first listing gave it.
    [[nodiscard]] int lane_own_tool_number(int slot_index) const override;
    [[nodiscard]] int lane_gcode_tool_number(int slot_index) const override;

    /// Tool names plus the feeder, tool sensor, swap commands and material
    /// source resolved from discovery.
    void set_discovery(const helix::PrinterDiscovery& discovery) override;

    // State queries
    [[nodiscard]] AmsType get_type() const override;

    /// The firmware's own type list, once a frame has carried it; nullopt leaves the edit
    /// unrestricted.
    [[nodiscard]] std::optional<std::vector<std::string>> get_supported_materials() const override;

    /// How long a swap a Z-Mod marker opened may run while Klipper never
    /// reads "Printing" before it counts as over: a real swap moves the
    /// toolhead within seconds, which turns idle_timeout to Printing.
    static constexpr std::chrono::seconds kMarkerSwapQuietGrace{30};

    /// A head's heater, as the printer reports it: temperature and target.
    struct HeadHeat {
        float temperature = 0.0f;
        float target = 0.0f;
    };

    /// Constant capability answers; see BackendTraits.
    static constexpr BackendTraits kTraits = [] {
        BackendTraits t;
        // No housing the tools share.
        t.has_physical_tray = false;
        // Every tool docks: the carriage can hold none.
        t.carriage_can_be_empty = true;
        // A slot's status is where its tool sits (carriage, dock, removed); nothing
        // here senses filament.
        t.slot_status_tracks_filament = false;
        // The label under each slot already names the head.
        t.should_hide_slot_tool_badge = true;
        // Reset is the changer's own initialization, which Recover offers.
        t.supports_reset = false;
        t.lane_noun = helix::ui::LaneNoun::Tool;
        t.select_slot_moves_toolhead = true;
        // A clear before the first frame sticks: the stored override and the
        // lane are cleared even for a tool not cached yet.
        t.clears_override_without_slot = true;
        return t;
    }();
    /// With a firmware feed command (Z-Mod's afclite shim), Load feeds filament
    /// and the firmware heats the head it feeds.
    static constexpr BackendTraits kTraitsWithFeed = [] {
        BackendTraits t = kTraits;
        t.load_feeds_filament = true;
        t.supports_auto_heat_on_load = true;
        return t;
    }();
    /// One extruder drive serving every tool (MedusaHC): a load or unload
    /// mounts the tool, heats it and moves filament through it itself, so the
    /// UI neither preheats nor treats a paused print as a time to do it, and a
    /// head that reads loaded still accepts Load.
    static constexpr BackendTraits kTraitsMountFeed = [] {
        BackendTraits t = kTraits;
        t.load_feeds_filament = true;
        t.supports_auto_heat_on_load = true;
        t.supports_auto_heat_on_unload = true;
        t.filament_ops_self_home = true;
        return t;
    }();
    /// A feed and an unload command, both owning their heat (WonderMaker ZR):
    /// the UI preheats neither way.
    static constexpr BackendTraits kTraitsWithFeedAndUnload = [] {
        BackendTraits t = kTraitsWithFeed;
        t.supports_auto_heat_on_unload = true;
        return t;
    }();
    /// Tools that are heads fixed to the machine (toolchanger_addon::
    /// fixed_head_extruders()): nothing docks, and which head is active says
    /// nothing about filament, so the active head still accepts Load.
    static constexpr BackendTraits kTraitsFixedHeads = [] {
        BackendTraits t = kTraits;
        t.carriage_can_be_empty = false;
        t.heads_are_fixed = true;
        t.load_feeds_filament = true;
        return t;
    }();
    [[nodiscard]] BackendTraits traits() const override {
        BackendTraits t = !fixed_head_extruders_.empty() ? kTraitsFixedHeads
                          : tool_feed_.present ? (tool_feed_.has_unload() ? kTraitsWithFeedAndUnload
                                                                          : kTraitsWithFeed)
                          : mounts_to_feed_    ? kTraitsMountFeed
                                               : kTraits;
        // A firmware feed that mounts a docked head changes tools inside the load
        // or unload, which a paused print cannot absorb: refused while paused.
        // Nothing homes, so a plain swap keeps the paused-swap confirmation.
        if (tool_feed_.present && tool_feed_.mounts_head) {
            t.filament_ops_mount_head = true;
        }
        t.tool_number_style = tool_number_style_;
        t.toolhead_style_hint = head_style_;
        return t;
    }

    /// Whether this machine moves filament only through the mounted tool
    /// (toolchanger_addon::feeds_through_mount()). Set from discovery.
    void set_mounts_to_feed(bool mounts) {
        mounts_to_feed_ = mounts;
    }

    /// toolchanger_addon::fixed_head_extruders(): each slot's extruder where the
    /// heads never dock, whose active one is `toolhead.extruder`. Empty on every
    /// machine that swaps tools. Set from discovery, before start().
    void set_fixed_head_extruders(std::vector<std::string> extruders) {
        fixed_head_extruders_ = std::move(extruders);
    }

    /// A load or unload running its mount-to-feed sequence, and not already
    /// unwinding, can be canceled: the heater goes off and the carriage goes
    /// back. The same predicate cancel() acts on. Main thread.
    [[nodiscard]] bool can_cancel_operation() const override;

    /// Load is the feed the firmware publishes for the head, and nothing without one. Mounting and
    /// parking are never a filament op: the toolhead tap and park_active_tool() do those.
    [[nodiscard]] HeadFilamentOps head_filament_ops(int head) const override;

    /// The answers head_filament_ops() gives, shared with the mock so its
    /// tool-changer persona cannot drift from this backend.
    /// @param feeds_head    The firmware publishes a feed for the head.
    /// @param cut_to_unload The machine's unload is a cut at the head (unload_is_manual()).
    [[nodiscard]] static HeadFilamentOps head_ops_for(bool feeds_head, bool cut_to_unload);

    /// One head per tool, fed from that tool's own slot.
    [[nodiscard]] int filament_head_count() const override {
        return get_system_info().total_slots;
    }
    /// A machine that moves filament through the mounted tool can work every
    /// tool in one run: Load all and Unload all pick several heads at once.
    [[nodiscard]] int max_heads_per_filament_op() const override {
        return mounts_to_feed_ ? get_system_info().total_slots : 1;
    }
    [[nodiscard]] std::optional<int> head_for_slot(int slot) const override {
        if (slot < 0 || slot >= get_system_info().total_slots) {
            return std::nullopt;
        }
        return slot;
    }
    [[nodiscard]] std::optional<int> head_source_slot(int head,
                                                      const AmsSystemInfo&) const override {
        return head_for_slot(head);
    }
    /// Nothing here senses filament in a head. A changer that mounts to feed
    /// knows only what its own runs did: true for a head a completed Load fed,
    /// until an Unload of it completes; nullopt otherwise.
    [[nodiscard]] std::optional<bool> head_has_filament(int head) const override;

    /// Z-Mod's Creator 5 has no automatic unload: the user cuts the filament at
    /// the head and pulls it out by hand.
    [[nodiscard]] bool unload_is_manual() const override {
        return zmod_c5_row_active();
    }

    /// A machine that swaps with its own T<n> commands names the physical tool in them, so
    /// ASSIGN_TOOL moves nothing there and the job's own tool numbers are rewritten instead. That
    /// needs the HelixPrint plugin and a local copy of the file; remap_block() gates the picker on
    /// both.
    [[nodiscard]] RemapStrategy get_remap_strategy() const override {
        // Where the print start carries the map, the firmware routes each T<n>
        // itself: rewriting the job too would map every tool twice.
        return tool_commands_.present && !print_start_takes_tool_slots_
                   ? RemapStrategy::GcodeRewrite
                   : RemapStrategy::Native;
    }

    /// Identity until ASSIGN_TOOL rewrites it, and the firmware's.
    [[nodiscard]] bool owns_tool_mapping_table() const override {
        return true;
    }

    /// Every tool is a head of its own.
    [[nodiscard]] bool tool_numbers_name_lanes() const override {
        return false;
    }

    /// Each slot as its 1-based head, where the print start takes the map
    /// (helix::print_start).
    [[nodiscard]] helix::PrintStartParams
    print_start_params(const std::map<int, int>& tool_slots) const override;

    /// Extruder N feeds from slot N, which FilamentConsumptionTracker follows.
    [[nodiscard]] std::optional<int> slot_for_extruder(int extruder_idx) const override {
        if (extruder_idx < 0 || extruder_idx >= static_cast<int>(get_system_info().total_slots)) {
            return std::nullopt;
        }
        return extruder_idx;
    }

    // Path visualization (PARALLEL topology for tool changers)
    [[nodiscard]] PathTopology get_topology() const override;
    [[nodiscard]] PathSegment get_filament_segment() const override;
    [[nodiscard]] PathSegment get_slot_filament_segment(int slot_index) const override;

    /// Z-Mod's Creator 5 switches on runout to the next head whose color and type both match, with
    /// no setting to write.
    [[nodiscard]] helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const override;

    /// A dock-sensor fault in its own words. The generic load dialog's Retry would mount the very
    /// tool nobody can vouch for.
    [[nodiscard]] std::optional<helix::ErrorEvent> current_error() const override;
    [[nodiscard]] PathSegment infer_error_segment() const override;

  protected:
    // Operations. Gated by AmsSubscriptionBackend's NVI wrapper.
    AmsError do_load_filament(int slot_index) override;
    AmsError do_unload_filament(int slot_index) override;
    /// Load all / Unload all on a mount-to-feed changer: one sequenced run over
    /// the tools.
    AmsError do_filament_batch(const std::vector<int>& slots, bool load) override;
    /// A select mounts the head. do_change_tool() takes a SLOT too, not a tool number: a tap on a
    /// lane mounts the head in it, whatever number ASSIGN_TOOL gave that head, so SELECT_TOOL is
    /// sent the tool's name and a T<n> macro the number the listing gives that tool now. What
    /// crosses between numbers and slots goes through the tool map.
    AmsError do_select_slot(int slot_index) override;

  public:
    /// A machine whose own swap commands have no unmount can only trade one
    /// tool for another.
    [[nodiscard]] bool supports_tool_park() const override {
        return !tool_commands_.present || !tool_commands_.unselect.empty();
    }
    [[nodiscard]] std::string head_select_gcode(int tool) const override;
    AmsError park_active_tool() override final {
        return run_park_active_tool(supports_tool_park());
    }

    /// Sends the feeder's own open or close command, refused while a print or
    /// a swap holds the machine: the gripper is all that holds the filament.
    AmsError set_feeder_open(bool open) override;
    [[nodiscard]] bool supports_feeder_control() const override {
        return feeder_.present;
    }
    [[nodiscard]] bool feeder_open() const override;

    /// Only the tool on the carriage, where a head's filament is not known apart from it.
    [[nodiscard]] bool can_unload_from_toolhead(int slot_index) const override;

    /// The same rule as can_unload_from_toolhead(): the context menu offers what either allows, and
    /// neither may read true while the dock sensors cannot say what is mounted.
    [[nodiscard]] bool slot_is_actively_loaded(int slot_index) const override;

    /// A per-head filament switch (WonderMaker ZR's filament<n>) reading filament,
    /// on a head the firmware can unload. False everywhere else.
    [[nodiscard]] bool slot_has_filament_at_toolhead(int slot_index) const override;

    /// A docked tool can be unloaded where the unload mounts it first (mount-to-feed) or changes to
    /// it (fixed heads). Not while the dock sensors are faulted: the mount depends on them.
    [[nodiscard]] bool slot_filament_parked_in_toolhead(int slot_index) const override;

    /// SELECTING, or UNLOADING then SELECTING where the controller names the direction. A
    /// mount-to-feed run adds the filament actions.
    [[nodiscard]] bool action_tracks_step_operation(AmsAction action) const override {
        // HEATING is what the sidebar shows from the tap until the first frame.
        if (mounts_to_feed_) {
            return action == AmsAction::SELECTING || ams_action_is_filament_operation(action);
        }
        return action == AmsAction::SELECTING || action == AmsAction::UNLOADING ||
               action == AmsAction::HEATING;
    }

    /// Says that the dock sensors cannot name the tool on the head.
    [[nodiscard]] std::string unload_blocked_reason(int slot_index) const override;

    /// Built from what this machine reports: the controller's `operation` and its gripper. One that
    /// reports neither gets a suppressed model, since the generic Heat/Feed/Purge steps describe no
    /// swap.
    [[nodiscard]] OperationStepModel get_operation_step_model(StepOperationType op) const override;

    [[nodiscard]] lv_subject_t* get_operation_step_index_subject(StepOperationType op) override;
    /// A mount-to-feed run knows whether it loads or unloads; nothing else is
    /// known here.
    [[nodiscard]] std::optional<StepOperationType> running_step_operation() const override;
    /// The heater of the tool a mount-to-feed run's step belongs to.
    [[nodiscard]] std::string step_heater(int step_index) const override;

    // has_per_slot_loaded_authority() stays false: the carriage tool is the only loaded state here,
    // and the slots' LOADED stamps are derived from it.

  protected:
    AmsError do_cancel() override;

  public:
    /// Ends a live mount-to-feed run with its heaters off and no carriage move,
    /// while the client can still carry it.
    void before_disconnect() override;
    /// Refuses while a swap the controller failed mid-print leaves its target
    /// tool too cold for the machine's own RESUME.
    void prepare_for_resume(int slot_index, ResumeReadyCallback on_ready) override;
    /// Sends the printer's nozzle-clean command; refused with no tool mounted,
    /// or while a print or another operation holds the toolhead.
    AmsError clean_nozzle();
    /// A mount-to-feed run ends here too, and any heaters-off a lost run still owes goes out.
    void on_klipper_restarted() override;
    /// Re-seeds the Z-Mod tool state (T_INFO) on each edge into READY.
    void on_klippy_ready() override;
    /// A mount-to-feed run ends: nothing it sent will be answered, and its
    /// cleanup waits for a printer that can take it.
    void on_connection_lost() override;

    // Configuration
    AmsError apply_user_edit(int slot_index, const SlotInfo& info) override;

    /// The T<n> record is a tool's only identity.
    [[nodiscard]] bool lane_record_is_only_identity() const override {
        return true;
    }
    /// Z-Mod's Creator 5 IFS reads its slots empty for a few seconds after
    /// Klipper starts; Z-Mod itself waits 30 s before it drops a slot's spool.
    [[nodiscard]] uint32_t lane_empty_settle_ms() const override {
        if (zmod_c5_row_active()) {
            return kZmodLaneEmptySettleMs;
        }
        return lane_feed_.present ? kLaneFeedEmptySettleMs : 0;
    }
    static constexpr uint32_t kZmodLaneEmptySettleMs = 30'000;
    /// Long enough to ride out a feeder switch that blinks while filament is pushed in or Klipper
    /// starts, short of the time a person needs to change the spool.
    static constexpr uint32_t kLaneFeedEmptySettleMs = 5'000;
    void lane_reads_empty(int slot_index) override {
        forget_edit_awaiting_echo(slot_index);
    }
    void remember_lane_spool(int slot_index) override;
    [[nodiscard]] bool lane_holds_another_spool(int slot_index) const override;
    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;
    /// can_set_tool_mapping() for a caller that holds mutex_.
    [[nodiscard]] AmsError can_set_tool_mapping_locked(int tool_number, int slot_index) const;
    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override;

    /// One ASSIGN_TOOL: tool @p tool_name takes G-code number @p number.
    struct ToolAssignment {
        std::string tool_name;
        int number = -1;
    };

    /// The ASSIGN_TOOLs that give slot @p slot_index's tool G-code number
    /// @p tool_number, and the tool map updated to match. klipper-toolchanger's
    /// assign_tool() deletes the lookup entry under the tool's previous number
    /// whichever tool holds it, so a number taken from a tool that keeps its own
    /// leaves that tool unselectable ("Tool #n is not assigned"). The tool
    /// holding @p tool_number therefore swaps onto the moving tool's old number
    /// through a spare one, and every tool keeps a number of its own. Caller
    /// holds mutex_.
    std::vector<ToolAssignment> plan_tool_assignment_locked(int tool_number, int slot_index);

    /// The lowest spare number a plan parks a tool on: far past any slicer's
    /// tool numbers, because Klipper keeps the T<n> command ASSIGN_TOOL
    /// registers for it until a restart, and that command then selects no tool
    /// (it docks the mounted one). The tool map, home numbers and remap targets
    /// ignore numbers from here up.
    static constexpr int kSpareToolNumberBase = 1000;

    /// Send @p plan as ONE script, so Klipper runs its ASSIGN_TOOLs in order
    /// with no status frame or other request between them, or refuse when this
    /// machine has no ASSIGN_TOOL. The one emitter, so the refusal cannot be
    /// reached around.
    AmsError send_tool_assignments(const std::vector<ToolAssignment>& plan);

    /// A lane is one toolhead, and ASSIGN_TOOL gives each toolhead one G-code
    /// number: two file tools cannot share one.
    [[nodiscard]] bool lane_answers_to_one_tool() const override {
        return !tool_commands_.present;
    }

    /// toolchanger_addon::resolve_feeder(). Absent offers no feeder action.
    void set_feeder(helix::toolchanger_addon::Feeder feeder) {
        feeder_ = std::move(feeder);
    }

    /// Dock-sensor reader. When set, its answer overrides toolchanger.tool_number.
    void set_tool_sensor(helix::toolchanger_addon::ToolSensor sensor) {
        tool_sensor_ = std::move(sensor);
        // Z-Mod's markers name the direction by construction, and a step bar built before the first
        // one snapshots this latch.
        if (zmod_c5_row_active()) {
            direction_reported_ = true;
        }
    }
    /// Swap commands for a machine without klipper-toolchanger. Absent leaves
    /// SELECT_TOOL/UNSELECT_TOOL in place.
    void set_tool_commands(helix::toolchanger_addon::ToolCommands commands) {
        tool_commands_ = std::move(commands);
    }

    /// A macro package (VRTX) whose T<n> commands wrap SELECT_TOOL. Absent leaves a
    /// mount as SELECT_TOOL.
    void set_swap_macro(helix::toolchanger_addon::SwapMacro macro) {
        std::lock_guard<std::mutex> lock(mutex_);
        swap_macro_ = std::move(macro);
    }

    /// toolchanger_addon::clean_nozzle_gcode(): empty offers no Clean nozzle.
    void set_clean_nozzle_gcode(std::string gcode) {
        std::lock_guard<std::mutex> lock(mutex_);
        clean_nozzle_gcode_ = std::move(gcode);
    }

    /// toolchanger_addon::resume_rule(): a floor of 0 for a machine whose
    /// controller has no temperature rule on resume.
    void set_resume_rule(helix::toolchanger_addon::ResumeRule rule) {
        std::lock_guard<std::mutex> lock(mutex_);
        resume_rule_ = std::move(rule);
    }

    /// Filament feed through the firmware's own shim. Absent, Load is refused.
    void set_tool_feed(helix::toolchanger_addon::ToolFeed feed) {
        tool_feed_ = std::move(feed);
    }

    /// The firmware material store this machine keeps. Absent means
    /// HelixScreen's own store is the only one.
    void set_material_source(helix::toolchanger_addon::MaterialSource source) {
        std::lock_guard<std::mutex> lock(mutex_);
        material_source_ = std::move(source);
    }

    /// The firmware's feeder with one channel per lane. Absent means nothing senses
    /// filament ahead of the heads.
    void set_lane_feed(helix::toolchanger_addon::LaneFeed feed) {
        std::lock_guard<std::mutex> lock(mutex_);
        lane_feed_ = std::move(feed);
    }

    // Device Actions -- the feeder, when the machine has one.
    [[nodiscard]] std::vector<helix::printer::DeviceSection> get_device_sections() const override;
    [[nodiscard]] std::vector<helix::printer::DeviceAction> get_device_actions() const override;
    AmsError do_execute_device_action(const std::string& action_id, const std::any& value) override;

  protected:
    // Allow test helper access to private members
    friend class ToolChangerCharHelper;
    friend class ToolChangerTestAccess;

    // AmsSubscriptionBackend hooks
    AmsError additional_start_checks() override;

    /// Post-start work. Loads the slot-override store here and NOT in
    /// additional_start_checks(), which start() calls with mutex_ held.
    void on_started() override;
    void handle_status(const nlohmann::json& status) override;
    const char* backend_log_tag() const override {
        return "[AMS ToolChanger]";
    }

    [[nodiscard]] AmsError plan_job_locked(const JobRequest& want, JobPlan& plan) const override;
    void on_job_started_locked(const JobRequest& want, const JobPlan& plan) override;
    void on_job_ended_locked(JobKind kind, const JobPlan& plan, JobOutcome outcome) override;

    [[nodiscard]] helix::ams::EditPlan plan_edit_locked(int slot_index, const SlotInfo& before,
                                                        const SlotInfo& edited) const override;
    [[nodiscard]] std::function<void()>
    on_edit_started_locked(int slot_index, const SlotInfo& before, const SlotInfo& edited) override;
    void record_edit_locked(int slot_index, const SlotInfo& edited) override;

    /// No frame restates a slot, so what an earlier paint left of the record goes first.
    void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) override {
        show_stated_temps_locked(slot_index, slot);
    }
    void paint_lanes_locked();

    /// What the changer itself says it is doing, and the status line's words for it (a catalog
    /// key or the firmware's own text). Shown by the next show_operation_locked().
    void report_changer_locked(AmsAction action, std::string detail = {});
    /// See report_changer_locked(). Guarded by mutex_.
    AmsAction changer_action_ = AmsAction::IDLE;
    std::string changer_detail_;
    void expire_action_locked() override;
    /// Publish what is under way: a mount-to-feed run, else our job and what the changer reports.
    void show_operation_locked();
    /// The head an unload means: @p slot_index, or the mounted one for a sentinel. Caller holds
    /// mutex_.
    [[nodiscard]] int head_to_unload_locked(int slot_index) const;

    /// Whether this machine's firmware holds each head's color and material
    /// (a material source with a writer, whose slots and palette a frame has
    /// carried): an edit writes them there, and the lane record copies them
    /// from the firmware. Caller holds mutex_.
    [[nodiscard]] bool firmware_holds_identity_locked() const;

    /// Copy each head's firmware color and material into its record, and end
    /// each record's unset state the firmware has stated past.
    void on_lane_records_read_locked() override;

    /// Whether head @p slot_index's record says the lane is unset over exactly
    /// the type and color the firmware states for it now
    /// (FilamentSlotOverride::cleared_over). Caller holds mutex_.
    [[nodiscard]] bool head_reads_unset_locked(int slot_index) const;
    /// File head @p slot_index's last firmware statement on its lane, and what
    /// the record copies from it at the next read: no type or color while
    /// head_reads_unset_locked(). Caller holds mutex_.
    void file_head_statement_locked(int slot_index);
    /// A Clear on a head whose firmware holds its identity: the record is
    /// rebuilt from @p info, and where the firmware has no "nothing set" value
    /// (@p mark_unset) it says the lane is unset over the firmware's statement.
    /// Caller holds mutex_.
    void persist_clear_beside_firmware_locked(int slot_index, const SlotInfo& info,
                                              bool mark_unset);
    [[nodiscard]] std::optional<AmsAction> step_action_locked() const override {
        return step_action_;
    }
    void on_stopping() override;
    void on_stopped() override;
    /// Whether filament reaches @p head only through the mounted tool: load and
    /// unload mount it themselves and put the carriage back afterwards.
    [[nodiscard]] bool needs_mount_to_feed(int head) const;

    /// Apply an add-on dock-sensor reading over the toolchanger's own claim.
    /// Caller holds mutex_.
    void apply_tool_sensor_locked(const helix::toolchanger_addon::ToolReading& reading);

  private:
    // Mount-to-feed (mount_feed_sequence.h)
    /// Start a Load (@p load) or Unload of @p heads' filament through the
    /// mounted tool, one head or several. Main thread.
    AmsError start_mount_feed(const std::vector<int>& heads, bool load);
    /// Everything a run needs, read off the printer: per-head temp and mount,
    /// the carriage restore, the printer's own macro, the (English) prompt.
    [[nodiscard]] helix::mount_feed::Request build_feed_request(const std::vector<int>& heads,
                                                                bool load);
    /// Send the run's current stage, or end the run when none is left.
    void send_feed_stage();
    void on_feed_stage_acked(uint64_t generation);
    /// @p connection_lost: the stage was dropped with the connection rather
    /// than refused by Klipper, so no cleanup can go out on it either.
    void on_feed_stage_failed(uint64_t generation, const std::string& message,
                              bool connection_lost = false);
    void on_feed_reply(helix::mount_feed::Reply reply);
    /// The console watcher's signal, once a reply or a dismissal arrives.
    void on_feed_signal(helix::mount_feed::ConsoleSignal signal);
    /// The backend stopping under a live run: the full cleanup goes out, best
    /// effort, and the run resets without waiting for an ack that may never
    /// arrive. Takes mutex_ and emits, so never under the lock.
    void abandon_feed_run_after_disconnect(bool restore_carriage);
    /// The printer can no longer take the run's gcode (a lost connection, a
    /// Klipper restart): end the run sending nothing, say so, and owe its
    /// heaters-off to the next moment Klippy is ready.
    void stop_feed_run_unreachable();
    /// A print holds the printer: end the run before it sends another stage.
    /// The print owns the heaters and the carriage, so nothing is undone.
    void stop_feed_run_for_print();
    /// Send the heaters-off a run stopped by stop_feed_run_unreachable() owes.
    /// Klippy must be ready: a status frame or a Klipper restart says it is.
    /// A print holding the printer owns those heaters: the debt is dropped
    /// unsent, with a toast naming them. After a lost connection it waits for
    /// a frame that says whether a print is running.
    void flush_owed_heaters_off();
    /// Add @p heads to owed_heaters_off_, keeping every head already owed.
    void owe_heaters_off(const std::vector<int>& heads);
    /// Record what @p run, completed, left in its heads (fed_heads_). Takes
    /// mutex_.
    void record_fed_heads(const helix::mount_feed::Run& run);
    /// Drop the run and every piece of state that mirrors it, publish IDLE
    /// (or the sensor fault the run held back), and emit. Main thread.
    void reset_feed_run();
    /// A swap stage acked but the dock sensors never confirmed it.
    void handle_swap_check_elapsed();
    /// The tool (slot) the stage in flight puts on the carriage, -1 for a park,
    /// when the dock sensors must confirm it before the run goes on; nullopt
    /// for a stage that swaps nothing, a cleanup, or a machine with no sensors.
    [[nodiscard]] std::optional<int> swap_to_confirm() const;
    /// The latest sensor reading places @p expected_slot on the carriage.
    [[nodiscard]] bool swap_confirmed_locked(int expected_slot) const;
    /// The latest sensor reading is a fault: -2, or the controller's own flag.
    [[nodiscard]] bool raw_sensor_fault_locked() const;
    /// The slot a dock-sensor tool number seats.
    [[nodiscard]] int slot_for_tool_locked(int tool) const;
    /// The stage in flight is done: move the run on.
    void advance_feed_run();
    /// A sensor frame arrived while an acked swap waits on confirmation.
    void recheck_swap();
    /// The dock sensors cannot vouch for the carriage under a live run: stop it
    /// without sending any swap, and say why.
    void on_feed_sensor_fault();
    /// Whether an unwinding run may send its restore swap. With dock sensors,
    /// only when no swap is in flight or waiting on them and they report no
    /// fault: a swap that failed partway leaves the carriage unknown. Without
    /// sensors there is nothing to consult, and the restore goes out. Main
    /// thread; takes mutex_.
    [[nodiscard]] bool carriage_trusted_for_restore() const;
    void set_swap_watchdog(bool armed);
    /// The operator wait outlived its timeout: unwind the run and say so.
    void handle_wait_elapsed(uint32_t elapsed_ms);
    /// Arm or drop the one-second timer that watches the operator wait. LVGL
    /// must be up for the timer; without it (unit tests) the wait is driven
    /// through handle_wait_elapsed() by hand.
    void set_wait_watchdog(bool armed);
    void feed_wait_tick();
    /// Why a run unwound early, for the toast that names what got done.
    enum class FeedStopReason : uint8_t {
        Cancelled,
        TimedOut,
        Failed,
        SensorFault,
        Unreachable,
        PrintStarted,
        /// Canceled while a swap was under way: the swap finished first, and
        /// the carriage stays as it left it.
        CancelledAfterSwap
    };
    /// A run stopping early says what it did finish. A single tool's Cancel
    /// stays silent; everything else accounts for itself. @p completed was
    /// read off the run BEFORE its unwind: abort() collapses the stage list
    /// the answer is derived from. @p carriage_restored false says the
    /// carriage was left where the stop found it. @p left_heating names the
    /// tools whose heaters the stop leaves set.
    void toast_partial_run(FeedStopReason why, const std::vector<int>& completed,
                           bool carriage_restored = true,
                           const std::vector<int>& left_heating = {});
    /// "Tool 3's nozzle is still heating", or the plural for several tools;
    /// empty for none.
    [[nodiscard]] std::string still_heating_sentence(const std::vector<int>& heads) const;
    /// A completed Unload leaves the strand in the tube for the operator to
    /// pull out by hand: say so, naming every tool the run unloaded.
    void toast_unload_complete();
    /// @p heads as lane labels joined with ", " ("Tool 2, Tool 4").
    [[nodiscard]] std::string feed_lane_list(const std::vector<int>& heads) const;
    /// "Tool 2", or "T1" in G-code style: how this backend's messages name a head.
    [[nodiscard]] std::string head_label(int head) const;
    /// head_label() for a caller that holds mutex_.
    [[nodiscard]] std::string head_label_locked(int head) const;
    /// One toast about a run, with the no-LVGL test guard in one place.
    void show_feed_toast(const std::string& message, NoticeSeverity severity);
    void register_mount_feed_listener();
    void unregister_mount_feed_listener();
    /// The command that mounts @p slot_index, and the one that parks.
    [[nodiscard]] std::string mount_gcode(int slot_index) const;
    /// Why a mount of @p slot_index cannot be sent (untranslated, pass through lv_tr()), or
    /// nullptr. Under a macro package every mount goes through its T<n> command, so a tool
    /// whose number has none is refused rather than mounted with a raw SELECT_TOOL.
    /// Caller holds mutex_.
    [[nodiscard]] const char* mount_refusal_locked(int slot_index) const;
    /// The TOOL= argument naming the [tool @p tool_name] object, for
    /// klipper-toolchanger's SELECT_TOOL and ASSIGN_TOOL.
    [[nodiscard]] static std::string tool_object_arg(const std::string& tool_name);
    /// The refusal a swap gets while the dock sensors cannot identify the tool.
    [[nodiscard]] static AmsError sensor_fault_refusal(const char* operation);
    [[nodiscard]] std::string park_gcode() const;

    bool mounts_to_feed_ = false;
    /// See set_fixed_head_extruders(). Read-only after start().
    std::vector<std::string> fixed_head_extruders_;
    /// toolchanger_addon::tool_number_style() of the discovered printer. Set
    /// by set_discovery() before start(), read-only after.
    helix::ui::ToolNumberStyle tool_number_style_ = helix::ui::ToolNumberStyle::Physical;
    /// toolchanger_addon::head_style() of the discovered printer: the head an add-on such as
    /// MedusaHC carries. Set by set_discovery() before start(), read-only after.
    helix::ToolheadStyle head_style_ = helix::ToolheadStyle::AUTO;
    /// A mount-to-feed load's purge past the nozzle, from the purge_length
    /// device setting. Guarded by mutex_.
    int purge_mm_ = helix::mount_feed::kDefaultPurgeMm;
    /// The run in progress. Main thread only; feed_active_ mirrors it under mutex_.
    std::optional<helix::mount_feed::Run> feed_run_;
    helix::CleanupHold feed_heater_hold_;
    uint64_t feed_generation_ = 0;
    bool feed_active_ = false;
    AmsAction feed_action_ = AmsAction::IDLE;
    int feed_phase_ = -1;
    std::optional<AmsAction> feed_step_action_;
    /// Watches the operator prompt while it is up. Main thread (lv_timer).
    helix::ui::LvglTimerGuard feed_wait_timer_;
    /// When the watchdog last advanced the wait: each tick hands the run only
    /// the time since the one before.
    std::chrono::steady_clock::time_point feed_wait_last_tick_{};
    /// The clock the operator-wait watchdog and the marker swap's grace read;
    /// a test steps it by hand.
    std::function<std::chrono::steady_clock::time_point()> feed_clock_ = [] {
        return std::chrono::steady_clock::now();
    };
    /// Heads whose heaters a run stopped by stop_feed_run_unreachable() left
    /// on. Main thread.
    std::vector<int> owed_heaters_off_;
    /// print_stats.state from the latest frame that carried it; empty until
    /// one does. Read off the frame itself, because PrinterState may apply the
    /// same frame after this backend does. Main thread.
    std::string frame_print_state_;
    /// Whether frame_print_state_ describes the printer as it is now: false
    /// from a lost connection until a frame names print_stats.state again,
    /// since the reconnect may find a print that started meanwhile. Main
    /// thread.
    bool frame_print_state_current_ = true;
    /// The last toast a feed run raised, recorded before the LVGL guard so
    /// unit tests can pin the wording without a display.
    std::string feed_last_toast_;
    NoticeSeverity feed_last_toast_severity_ = NoticeSeverity::INFO;
    /// The stage in flight swaps the carriage. Guarded by mutex_.
    bool feed_swap_in_flight_ = false;
    /// The stage in flight is the operator prompt. Guarded by mutex_.
    bool feed_prompt_up_ = false;
    /// A sensor fault arrived under a live run. Set under mutex_ by the frame,
    /// acted on (main thread) once the frame is applied.
    bool feed_sensor_fault_ = false;
    /// An acked swap waiting for the dock sensors to report it. Main thread.
    struct SwapCheck {
        uint64_t generation = 0;
        int expected_slot = -1;
    };
    std::optional<SwapCheck> feed_swap_check_;
    /// Cancel arrived while a swap stage was under way. The run stays busy
    /// until that swap settles (its ack and the sensors' confirmation, or its
    /// failure), then unwinds without a restore. Main thread.
    bool feed_cancel_after_swap_ = false;
    /// How long an acked swap may wait for the frame that confirms it.
    /// Moonraker batches status frames, so the answer can lead the frame.
    static constexpr uint32_t kSwapConfirmGraceMs = 3000;
    helix::ui::LvglTimerGuard feed_swap_timer_;
    /// The dock sensors' latest word, whatever the fault rule made of it.
    /// Moonraker republishes only what changed, so these persist across frames
    /// that do not name them. Guarded by mutex_.
    std::optional<int> sensor_tool_reading_;
    bool sensor_fault_reported_ = false;
    /// The controller's own message for its last failed operation, empty when
    /// it has none. Shown in the fault dialog, or once as a toast when the
    /// failure is not on screen as a fault. Guarded by mutex_.
    std::string controller_failure_;
    /// The controller's raw `sensor_error` latch, whatever the fault rule made
    /// of it: set only by a failed operation, so a last_error beside a clear
    /// latch (a failed initialization) is no tool change failure.
    bool controller_failure_latched_ = false;
    /// The failure already put in front of the user, by this toast or by a
    /// mount-to-feed run's own, so one failure is told once.
    std::string controller_failure_noticed_;
    /// The controller's `target_tool`: the tool its last operation was moving
    /// to, -1 for none. Persists across frames that do not name it. Guarded by
    /// mutex_.
    int controller_target_tool_ = -1;
    /// See set_clean_nozzle_gcode(). Guarded by mutex_.
    std::string clean_nozzle_gcode_;
    /// See set_resume_rule(). Guarded by mutex_.
    helix::toolchanger_addon::ResumeRule resume_rule_;
    /// A toast apply_tool_sensor_locked() decided on, whole and ready to show
    /// once mutex_ is free, and how loud.
    std::string pending_failure_toast_;
    NoticeSeverity pending_failure_severity_ = NoticeSeverity::WARNING;
    /// The controller's failure as the user reads it: the swap's target tool
    /// when the controller named one, then its own message. Caller holds mutex_.
    [[nodiscard]] std::string controller_failure_text_locked() const;
    /// The tool the machine's RESUME picks again before continuing, when that
    /// RESUME runs the controller's temperature rule; -1 otherwise. It picks
    /// after a failed swap, or when the tool on the carriage is not the
    /// controller's target_tool. Caller holds mutex_.
    [[nodiscard]] int recovery_target_locked() const;
    /// "Tool 3 (T2)" for a valid @p target. Caller holds mutex_.
    [[nodiscard]] std::string target_tool_label_locked(int target) const;

    /// Z-Mod's Creator 5 row narrates its swaps through gcode-response markers
    /// (toolchanger_addon::parse_zmod_marker) rather than a status object, so
    /// on_started() subscribes notify_gcode_response for that row alone and
    /// on_stopping() tears the subscription down.
    void register_zmod_marker_listener();
    void unregister_zmod_marker_listener();
    /// Main-thread half of the marker listener: classifies the line and folds a
    /// matching marker into the same phase machinery a status frame drives.
    void on_zmod_marker_line(const std::string& line);
    /// Whether the active provider row is Z-Mod's Creator 5 changer.
    [[nodiscard]] bool zmod_c5_row_active() const {
        return tool_sensor_.present &&
               tool_sensor_.provider_name == toolchanger_addon::kZmodC5ProviderName;
    }
    /// Fold one afclite status frame in: fault flag to the error surface,
    /// activity word and lane map to the log.
    void apply_afc_state_locked(const helix::toolchanger_addon::AfcStateReading& afc);
    /// Latch each afclite lane's spool_id; a lane whose spool changed owes a
    /// lane_data re-read. Caller holds mutex_.
    void
    apply_afc_lane_spools_locked(const std::vector<helix::toolchanger_addon::AfcLaneSpool>& spools);
    /// Ask Z-Mod where every tool sits (T_INFO is read-only). Its answer fixes
    /// the boot state on firmware whose active_tool_id only recomputes inside
    /// its own commands. Sent only while Klipper reads READY: a start ahead of
    /// READY leaves it to on_klippy_ready(), so each connect sends it once.
    void query_zmod_tool_state();

  private:
    /// Feeder this machine exposes; absent unless set_feeder() said otherwise.
    helix::toolchanger_addon::Feeder feeder_;
    /// Absent on every tool changer without dock sensors.
    helix::toolchanger_addon::ToolSensor tool_sensor_;
    /// Absent whenever klipper-toolchanger owns the swap.
    helix::toolchanger_addon::ToolCommands tool_commands_;
    /// Guarded by mutex_. Absent unless a macro package wraps SELECT_TOOL.
    helix::toolchanger_addon::SwapMacro swap_macro_;
    /// Guarded by mutex_. The offsets entry opens the printer's own prompt.
    bool prompt_calibration_ = false;
    helix::toolchanger_addon::ToolFeed tool_feed_;
    /// Firmware material store this machine keeps; absent unless
    /// set_material_source() said otherwise.
    helix::toolchanger_addon::MaterialSource material_source_;
    /// Latched from the material source. Each arrives only in frames that
    /// changed it, so a frame without it is not a clearing.
    std::optional<std::vector<std::string>> firmware_valid_types_;
    std::optional<std::vector<std::pair<int, std::uint32_t>>> firmware_palette_;
    bool firmware_slots_seen_ = false;
    /// A head's material and color as the firmware stated them.
    struct HeadStatement {
        std::string material;
        std::optional<std::uint32_t> rgb;
        bool operator==(const HeadStatement& other) const {
            return material == other.material && rgb == other.rgb;
        }
        bool operator!=(const HeadStatement& other) const {
            return !(*this == other);
        }
    };
    /// Each head's statement as the firmware last made it, so a frame restating
    /// it is not taken for a change. Under mutex_.
    std::vector<std::optional<HeadStatement>> firmware_slot_values_;
    /// Per head, the material and color the firmware states for a head that
    /// holds filament; what on_lane_records_read_locked() copies into the
    /// record. Under mutex_.
    std::vector<std::optional<std::pair<std::string, std::uint32_t>>> firmware_identity_;
    /// Per head, the material and 24-bit color its record named at
    /// remember_lane_spool(), or the edit that assigned it another spool;
    /// absent where the record named neither. Under mutex_.
    std::unordered_map<int, std::pair<std::string, std::uint32_t>> remembered_spool_;
    /// Each afclite lane's spool_id as last published, by lane name.
    std::unordered_map<std::string, int> afc_lane_spool_seen_;
    /// Latest per-dock occupancy from the dock sensors, indexed by slot: true
    /// seated, false empty, nullopt never reported. Kept across frames, because
    /// Moonraker republishes only what CHANGED and a frame carrying just the
    /// tool number says nothing about the docks.
    std::vector<std::optional<bool>> dock_seated_;
    /// Per-head filament presence from the firmware's own slots (Z-Mod 1.7.4+
    /// hasFilament), nullopt never reported. Kept beside dock_seated_ because
    /// it answers a different question: docked says where the HEAD is, this
    /// says whether there is filament in it.
    std::vector<std::optional<bool>> head_filament_;
    helix::toolchanger_addon::LaneFeed lane_feed_;
    /// Everything the lane feeder has said, merged across frames.
    helix::toolchanger_addon::LaneFeedReading lane_feed_state_;
    /// The feeder's activity never ended and was shown as an error. Once a new operation clears
    /// that error, the same activity no longer shows, until the feeder reports a change.
    bool lane_feed_gave_up_ = false;
    /// Heads a completed mount-to-feed Load left filament in, by head; an
    /// Unload that completes clears its heads. Guarded by mutex_.
    std::vector<bool> fed_heads_;
    /// The afclite shim's standing fault text, set while its error_state flag
    /// reads true. Empty when the shim reports healthy (or is absent).
    std::string afclite_fault_message_;
    /// Last afclite activity word logged, so a frame repeating it stays silent.
    std::string last_afc_state_logged_;
    /// Last lane→tool map logged verbatim; identity is the expected answer, and
    /// a firmware that remaps is exactly what a field capture needs to see.
    std::string last_lane_map_logged_;
    /// Whether the printer's macro list carries T_INFO (the read-only tool
    /// state query Z-Mod ships on the C5).
    bool tinfo_macro_present_ = false;
    /// The print start takes this print's tool map (print_start_params()). Set
    /// once by set_discovery() before start() and read-only afterwards.
    bool print_start_takes_tool_slots_ = false;
    /// Whether the T_INFO block currently in flight on the console has named a
    /// HEAD row; the block-end line is what turns "no HEAD row" into "the
    /// carriage is empty".
    bool tinfo_block_saw_head_ = false;
    /// The gripper, and whether this machine has ever reported it: only one that does gets the
    /// release and grip steps. Never unlatched, since a frame names only what changed.
    bool feeder_open_ = false;
    bool feeder_state_reported_ = false;
    /// Dock sensors cannot say what is on the head. current_slot holds the last known tool through
    /// it.
    bool sensor_error_ = false;
    /// The gripper has opened during the operation running now. Until then, idle with the gripper
    /// closed is the wait before the carriage moves, not the closing grip.
    bool feeder_opened_this_operation_ = false;
    /// Whether this machine's phase word names the swap DIRECTION. Latched from
    /// ToolReading::phase_names_direction, which is answerable from the first
    /// status frame - the phase WORDS are not, since "picking" only appears once
    /// a swap is already running and the step bar has to be built before that.
    bool direction_reported_ = false;
    /// The controller's last phase word, latched across frames that do not
    /// carry one; empty until one arrives, and cleared by a Klipper restart or
    /// a lost connection. Guarded by mutex_.
    std::string last_operation_word_;
    /// The phase source has said `idle` at least once, so a busy word in
    /// last_operation_word_ can be trusted to end. Z-Mod's markers name only
    /// the direction and never say idle. Guarded by mutex_.
    bool operation_idle_reported_ = false;
    /// Klipper's idle_timeout.state as the latest frame naming it read it: true
    /// for "Printing". nullopt until a frame names it, and again from a lost
    /// connection. Guarded by mutex_.
    std::optional<bool> klipper_printing_;
    /// A swap or load the console started (an _T_IN, a print's start sequence). Z-Mod never says
    /// idle, so Klipper leaving "Printing" ends it (end_marker_swap_on_idle_locked()). Guarded by
    /// mutex_.
    bool marker_swap_open_ = false;
    /// Klipper has read "Printing" since that swap opened, or no frame had
    /// named its state when it did. Guarded by mutex_.
    bool marker_swap_saw_printing_ = false;
    /// When that swap opened, on feed_clock_. Guarded by mutex_.
    std::chrono::steady_clock::time_point marker_swap_opened_at_{};
    /// Fold a frame's idle_timeout.state in, ending an open marker swap once
    /// Klipper stops executing, or once kMarkerSwapQuietGrace has passed with
    /// Klipper not reading "Printing". Every frame runs it, so the grace needs
    /// no timer. True when the action changed. Caller holds mutex_.
    bool end_marker_swap_on_idle_locked(const nlohmann::json& params);
    /// The controller's current or last operation is a park, not a swap: it
    /// opened on `dropping` with no `changing` before it (MHC_DROP), or it is
    /// a park this backend dispatched. Its target_tool is then the tool being
    /// parked. Guarded by mutex_.
    bool controller_op_is_park_ = false;
    /// A phase word has said the operation runs, so the next idle frame ends it (see the
    /// opening-frame hold in apply_tool_sensor_locked()). Cleared when it ends and when the next
    /// starts.
    bool operation_confirmed_ = false;

    /// What the step at system_info_.operation_phase projects to, written with
    /// it. get_system_info() publishes it as the action while a swap runs.
    std::optional<AmsAction> step_action_;

    /// feeder_state_reported_ and direction_reported_ as get_operation_step_model() last read them:
    /// the sidebar takes the model once, so resolve_step_locked() resolves every index against
    /// these. Uncaptured means no model was asked for yet, and the live latches count.
    mutable bool step_model_captured_ = false;
    mutable bool step_model_feeder_reported_ = false;
    mutable bool step_model_direction_reported_ = false;

    /// Caller holds mutex_.
    void parse_toolchanger_state(const nlohmann::json& tc_data);

    /// Latch one firmware material reading: the types and palette it carried,
    /// and each slot's material and color filed as vendor-cache observations.
    /// Caller holds mutex_.
    void apply_material_reading_locked(const helix::toolchanger_addon::MaterialReading& reading);

    /// Is this slot's toolhead on the carriage, as far as anything can tell?
    /// The one rule behind can_unload_from_toolhead() and
    /// slot_is_actively_loaded(), which ask it for different reasons and must
    /// not be able to disagree. Caller holds mutex_.
    [[nodiscard]] bool slot_is_mounted_locked(int slot_index) const;

    /// The step `operation` maps to under the model this machine gets: its index
    /// (-1 when the phase maps to none) and the action it projects to.
    struct ResolvedStep {
        int index = -1;
        std::optional<AmsAction> action;
    };

    /// `mid_operation` says whether a swap was running when the frame arrived,
    /// which is the only thing separating the closing grip of one from the
    /// resting closed gripper. Caller holds mutex_.
    ResolvedStep resolve_step_locked(const std::string& operation, bool mid_operation) const;

    /// The store is the only source of filament identity here, so a clear blanks every field:
    /// nothing will restate them.
    [[nodiscard]] helix::ams::KeptOnClear kept_on_clear() const override {
        return {.material = false, .color = false, .temperatures = false};
    }

    /// Caller holds mutex_.
    void parse_tool_state(const std::string& tool_name, const nlohmann::json& tool_data);

    /// Every slot's status from the carriage tool, so it cannot disagree with current_slot. Caller
    /// holds mutex_.
    void refresh_slot_statuses_locked();

    /// Merge one frame of the lane feeder. Caller holds mutex_.
    void apply_lane_feed_locked(const helix::toolchanger_addon::LaneFeedReading& reading);

    /// The slot fed by @p channel, or -1. Caller holds mutex_.
    [[nodiscard]] int slot_for_channel_locked(int channel) const;

    /// Whether the feeder has filament for @p slot_index; nullopt when no channel
    /// serves it or its switch was never reported. Caller holds mutex_.
    [[nodiscard]] std::optional<bool> lane_fed_locked(int slot_index) const;

    /// Drop what the lane feeder was doing, after a restart or a lost connection; the next full
    /// status states it again. Caller holds mutex_.
    void forget_lane_feed_activity_locked();

    /// What the lane feeder is doing: LOADING, UNLOADING or IDLE. Caller holds mutex_.
    [[nodiscard]] AmsAction lane_feed_action_locked() const;

    /// toolchanger.status as an action.
    static AmsAction status_to_action(const std::string& status);

    /// The busy action a controller phase word means (`changing`/`picking`
    /// SELECTING, `dropping` UNLOADING); nullopt for `idle` and anything else.
    static std::optional<AmsAction> operation_word_action(const std::string& operation);

    /// A slot per discovered tool.
    void initialize_tools();

    /// -1 when no tool has the name.
    [[nodiscard]] int find_slot_for_tool(const std::string& tool_name) const;

    /// The slot holding the tool klipper-toolchanger numbers @p tool_number, remaps included.
    /// Numbers can be gapped (T0, T2, T3). Before the listing arrives: the tool map, then the
    /// number itself. Caller holds mutex_.
    [[nodiscard]] int slot_for_tool_number_locked(int tool_number) const;

    /// The G-code number the printer's listing gives slot @p slot_index's
    /// tool, -1 when the listing names no number for it. Caller holds mutex_.
    [[nodiscard]] int listed_number_for_slot_locked(int slot_index) const;
    /// lane_own_tool_number() for a caller that holds mutex_.
    [[nodiscard]] int own_tool_number_locked(int slot_index) const;

    /// Restate the tool map (badges and op-button lanes) from the printer's
    /// listing, so each slot is badged with its tool's G-code number. False,
    /// and the map untouched, when no complete listing has arrived. Caller
    /// holds mutex_.
    bool apply_listing_to_tool_map_locked();

    /// Forget the tool listing and the home numbers taken from it, for a
    /// connection or Klipper that may come back numbered differently. Caller
    /// holds mutex_.
    void clear_tool_listing_locked();

    /// Seat current_tool/current_slot/filament_loaded from toolchanger.tool_number.
    /// @note Must be called while holding mutex_.
    void seat_tool_number_locked(int tool_number);

    /// toolchanger.status last read as a swap under way. Guarded by mutex_.
    bool toolchanger_acts_ = false;
    /// toolchanger.status as last published; empty before the first frame.
    std::string changer_status_;
    /// toolhead.homed_axes holds x, y and z.
    bool all_axes_homed_ = false;
    /// What changer_status_ means for the changer, given what is homed.
    void apply_changer_status_locked();

    /// changer_action_ is a swap's. Caller holds mutex_.
    [[nodiscard]] bool swap_reported_locked() const;
    /// Follow a swap or load the console started, which only Klipper going idle ends. Caller
    /// holds mutex_.
    void open_marker_swap_locked();
    /// The step bar is off, and the next operation starts from its first step. Caller holds
    /// mutex_.
    void forget_steps_locked();

    /// The stages of a Z-Mod load the firmware runs itself. Guarded by mutex_.
    helix::toolchanger_addon::FwLoadSteps fw_load_;

    /// The head a firmware load heats and feeds, -1 when unknown. Guarded by mutex_.
    int fw_load_head_ = -1;

    /// Nullopt when the heater is unknown. Main thread.
    [[nodiscard]] virtual std::optional<HeadHeat> head_heat(int head) const;

    /// Lights the load stage once the heating stage's head has reached its
    /// target. Main thread; must NOT hold mutex_.
    void poll_fw_load_heat();

    /// Publish the firmware load's lit stage as the step. Caller holds mutex_.
    void publish_fw_load_locked();

    // Tool changer specific state
    std::vector<std::string> tool_names_; ///< Tool names from discovery
    /// klipper-toolchanger's listing, parallel arrays: listed_tool_names_[i]
    /// ("tool T2") answers to listed_tool_numbers_[i]. Cached separately because
    /// Moonraker sends only the one that changed.
    std::vector<int> listed_tool_numbers_;
    std::vector<std::string> listed_tool_names_;
    /// Each tool's number in the first complete listing that named it, which
    /// stands in for a tool with no configured number.
    std::map<std::string, int> home_tool_numbers_;
    /// The lowest spare a plan may park on: past every spare a plan left a tool
    /// parked on, which a listing may not show yet. Cleared with the listing.
    int spare_floor_ = 0;
    /// Configured numbers from [tool <name>] sections, lowercased names. They
    /// outrank home_tool_numbers_, which a remap made before connecting skews.
    std::unordered_map<std::string, int> configured_tool_numbers_;

    // Cached toolchanger state
    bool tools_initialized_{false}; ///< Have we received initial state?

    // Per-tool mounted state (for quick lookup)
    std::vector<bool> tool_mounted_; ///< Which tools are mounted
};

} // namespace helix
